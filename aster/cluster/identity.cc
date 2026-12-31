#include "aster/cluster/identity.h"

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <iterator>

#include "aster/storage/atomic_file.h"

extern "C" {
#include "aster/cluster/ed25519/ed25519.h"
}

namespace aster::cluster {
namespace {

bool FillRandom(unsigned char* out, size_t size) {
  while (size > 0) {
    const size_t chunk = size > 256 ? 256 : size;
    bool filled = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
      if (::getentropy(out, chunk) == 0) {
        filled = true;
        break;
      }
      if (errno != EINTR) break;
    }
    if (!filled) return false;
    out += chunk;
    size -= chunk;
  }
  return true;
}

Status RestrictOwnerOnly(const std::string& path) {
  if (::chmod(path.c_str(), 0600) != 0) {
    return Status::IoError("cannot restrict " + path);
  }
  return Status::Ok();
}

void Wipe(void* data, size_t size) {
  volatile unsigned char* bytes = static_cast<unsigned char*>(data);
  for (size_t i = 0; i < size; ++i) bytes[i] = 0;
}

constexpr auto kNonceLife = std::chrono::seconds(10);
// A greeting may be an hour off, the same skew the rest of the cluster
// allows. The nonce stays remembered for twice that, so a replay is refused
// for as long as the greeting's time would still be accepted.
constexpr uint64_t kSeenLifeSeconds = 2 * 3600;
constexpr std::string_view kSeenHeader = "ASTER-SEEN-1\n";

uint64_t WallSeconds() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}
constexpr size_t kMaxPending = 4096;
constexpr size_t kMaxSeen = 65536;
// A caller that is not a member is limited so the nonce table cannot fill
// before those nonces expire. The burst covers nodes that greet together.
constexpr double kJoinGreetingsPerSecond = 8;
constexpr double kJoinGreetingBurst = 2048;

Status ReadKey(const std::string& path, std::string* secret) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return Status::IoError("cannot read " + path);
  std::string bytes((std::istreambuf_iterator<char>(file)),
                    std::istreambuf_iterator<char>());
  if (bytes.size() != kNodeSeedBytes) {
    return Status::Corruption("damaged file " + path);
  }
  *secret = std::move(bytes);
  return Status::Ok();
}

}  // namespace

std::string GreetingMessage(uint32_t protocol, const Greeting& greeting) {
  Writer out;
  out.U32(protocol);
  out.Bytes(greeting.target);
  out.Bytes(greeting.from);
  out.Bytes(greeting.nonce);
  out.U64(greeting.time);
  out.Bytes(greeting.address);
  out.Bytes(greeting.public_key);
  return out.Take();
}

Status NodeIdentity::Generate() {
  unsigned char seed[kNodeSeedBytes];
  unsigned char public_key[kNodePublicKeyBytes];
  unsigned char secret_key[kNodeSecretKeyBytes];
  if (!FillRandom(seed, sizeof seed)) {
    return Status::IoError("cannot read random bytes");
  }
  ed25519_create_keypair(public_key, secret_key, seed);
  public_key_.assign(reinterpret_cast<char*>(public_key), kNodePublicKeyBytes);
  secret_key_.assign(reinterpret_cast<char*>(secret_key), kNodeSecretKeyBytes);
  seed_.assign(reinterpret_cast<char*>(seed), kNodeSeedBytes);
  Wipe(seed, sizeof seed);
  Wipe(secret_key, sizeof secret_key);
  return Status::Ok();
}

Result<std::unique_ptr<NodeIdentity>> NodeIdentity::Ephemeral() {
  std::unique_ptr<NodeIdentity> identity(new NodeIdentity());
  if (auto st = identity->Generate(); !st.ok()) return st;
  return identity;
}

Result<std::unique_ptr<NodeIdentity>> NodeIdentity::Open(
    const std::string& data_dir) {
  const std::string path = data_dir + "/NODEKEY";
  std::unique_ptr<NodeIdentity> identity(new NodeIdentity());
  if (::access(path.c_str(), F_OK) == 0) {
    if (auto st = RestrictOwnerOnly(path); !st.ok()) return st;
    if (auto st = ReadKey(path, &identity->seed_); !st.ok()) return st;
    unsigned char public_key[kNodePublicKeyBytes];
    unsigned char secret_key[kNodeSecretKeyBytes];
    ed25519_create_keypair(
        public_key, secret_key,
        reinterpret_cast<const unsigned char*>(identity->seed_.data()));
    identity->public_key_.assign(reinterpret_cast<char*>(public_key),
                                 kNodePublicKeyBytes);
    identity->secret_key_.assign(reinterpret_cast<char*>(secret_key),
                                 kNodeSecretKeyBytes);
    Wipe(secret_key, sizeof secret_key);
    identity->seen_path_ = data_dir + "/SEEN";
    if (auto st = identity->LoadSeen(); !st.ok()) return st;
    return identity;
  }
  if (auto st = identity->Generate(); !st.ok()) return st;
  if (auto st =
          WriteFileAtomic(path, identity->seed_, /*sync=*/true, /*mode=*/0600);
      !st.ok()) {
    return st;
  }
  if (auto st = RestrictOwnerOnly(path); !st.ok()) return st;
  identity->seen_path_ = data_dir + "/SEEN";
  if (auto st = identity->LoadSeen(); !st.ok()) return st;
  return identity;
}

std::string NodeIdentity::Sign(std::string_view message) const {
  std::string signature(kNodeSignatureBytes, '\0');
  ed25519_sign(reinterpret_cast<unsigned char*>(signature.data()),
               reinterpret_cast<const unsigned char*>(message.data()),
               message.size(),
               reinterpret_cast<const unsigned char*>(public_key_.data()),
               reinterpret_cast<const unsigned char*>(secret_key_.data()));
  return signature;
}

bool NodeIdentity::Verify(std::string_view public_key, std::string_view message,
                          std::string_view signature) {
  if (public_key.size() != kNodePublicKeyBytes ||
      signature.size() != kNodeSignatureBytes) {
    return false;
  }
  return ed25519_verify(
             reinterpret_cast<const unsigned char*>(signature.data()),
             reinterpret_cast<const unsigned char*>(message.data()),
             message.size(),
             reinterpret_cast<const unsigned char*>(public_key.data())) == 1;
}

std::string NodeIdentity::FreshNonce() {
  std::string nonce(kNodeNonceBytes, '\0');
  if (!FillRandom(reinterpret_cast<unsigned char*>(nonce.data()),
                  nonce.size())) {
    return {};
  }
  return nonce;
}

void NodeIdentity::Remember(std::string_view nonce, std::string_view target) {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(mu_);
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (it->second.until <= now) {
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
  if (pending_.size() >= kMaxPending) pending_.erase(pending_.begin());
  pending_[std::string(nonce)] = Pending{std::string(target), now + kNonceLife};
}

bool NodeIdentity::Confirm(std::string_view nonce, std::string_view confirmer) {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(mu_);
  const auto it = pending_.find(nonce);
  if (it == pending_.end() || it->second.until <= now) return false;
  // A seed greeting names the address that was dialled. The confirmer's id
  // is not known yet, and the nonce is spent either way.
  const bool seed = it->second.target.find(':') != std::string::npos;
  if (!it->second.target.empty() && it->second.target != confirmer && !seed) {
    return false;
  }
  pending_.erase(it);
  return true;
}

bool NodeIdentity::AcceptNonce(std::string_view nonce, bool keep) {
  if (nonce.size() != kNodeNonceBytes) return false;
  const auto steady = std::chrono::steady_clock::now();
  const uint64_t now = WallSeconds();
  std::lock_guard lock(mu_);
  // Expired nonces are dropped when the table is full. Until then a replay
  // is still refused, and each greeting does not scan the whole table.
  if (seen_.size() >= kMaxSeen) {
    for (auto it = seen_.begin(); it != seen_.end();) {
      if (it->second.until <= now) {
        it = seen_.erase(it);
      } else {
        ++it;
      }
    }
  }
  if (seen_.contains(nonce)) return false;
  // A nonce that is still inside the window is not forgotten. The greeting
  // could be replayed after that id becomes a member. A caller that is not
  // a member is limited instead, so the table cannot fill before the
  // nonces expire.
  if (!keep) {
    if (join_tokens_at_.time_since_epoch().count() == 0) {
      join_tokens_ = kJoinGreetingBurst;
      join_tokens_at_ = steady;
    }
    const double elapsed =
        std::chrono::duration<double>(steady - join_tokens_at_).count();
    join_tokens_ = std::min(kJoinGreetingBurst,
                            join_tokens_ + elapsed * kJoinGreetingsPerSecond);
    join_tokens_at_ = steady;
    if (join_tokens_ < 1) return false;
    join_tokens_ -= 1;
  }
  if (seen_.size() >= kMaxSeen) return false;
  seen_[std::string(nonce)] = Seen{now + kSeenLifeSeconds};
  // Written down before the greeting is accepted, so a restart still
  // refuses a replay of that greeting.
  if (auto st = SaveSeen(); !st.ok()) {
    seen_.erase(std::string(nonce));
    return false;
  }
  return true;
}

Status NodeIdentity::LoadSeen() {
  if (seen_path_.empty()) return Status::Ok();
  if (::access(seen_path_.c_str(), F_OK) == 0) {
    if (auto st = RestrictOwnerOnly(seen_path_); !st.ok()) return st;
  }
  std::ifstream file(seen_path_, std::ios::binary);
  if (!file) return Status::Ok();
  std::string text((std::istreambuf_iterator<char>(file)),
                   std::istreambuf_iterator<char>());
  const Status bad = Status::Corruption("damaged file " + seen_path_);
  if (!text.starts_with(kSeenHeader)) return bad;
  Reader in(std::string_view(text).substr(kSeenHeader.size()));
  const uint32_t n = in.Count(kNodeNonceBytes + 8);
  const uint64_t now = WallSeconds();
  std::map<std::string, Seen, std::less<>> seen;
  for (uint32_t i = 0; i < n; ++i) {
    std::string nonce = in.String();
    const uint64_t until = in.U64();
    if (!in.ok() || nonce.size() != kNodeNonceBytes) return bad;
    if (until > now) seen[std::move(nonce)] = Seen{until};
  }
  if (!in.Done()) return bad;
  std::lock_guard lock(mu_);
  seen_ = std::move(seen);
  return Status::Ok();
}

Status NodeIdentity::SaveSeen() const {
  if (seen_path_.empty()) return Status::Ok();
  const uint64_t now = WallSeconds();
  Writer out;
  uint32_t kept = 0;
  for (const auto& [nonce, seen] : seen_) {
    (void)nonce;
    if (seen.until > now) ++kept;
  }
  out.U32(kept);
  for (const auto& [nonce, seen] : seen_) {
    if (seen.until <= now) continue;
    out.Bytes(nonce);
    out.U64(seen.until);
  }
  const Status written =
      WriteFileAtomic(seen_path_, std::string(kSeenHeader) + out.str(),
                      /*sync=*/true, /*mode=*/0600);
  if (!written.ok()) return written;
  return RestrictOwnerOnly(seen_path_);
}

std::string NodeIdentity::Known(const std::string& id) const {
  std::lock_guard lock(mu_);
  const auto it = keys_.find(id);
  return it == keys_.end() ? std::string() : it->second;
}

bool NodeIdentity::RememberKey(const std::string& id,
                               std::string_view public_key) {
  if (public_key.size() != kNodePublicKeyBytes) return false;
  std::lock_guard lock(mu_);
  std::string& stored = keys_[id];
  if (stored == public_key) return false;
  stored = std::string(public_key);
  return true;
}

void NodeIdentity::ForgetKey(const std::string& id) {
  std::lock_guard lock(mu_);
  keys_.erase(id);
}

std::vector<std::string> NodeIdentity::KnownIds() const {
  std::lock_guard lock(mu_);
  std::vector<std::string> ids;
  ids.reserve(keys_.size());
  for (const auto& [id, _] : keys_) ids.push_back(id);
  return ids;
}

void NodeIdentity::WriteKeys(Writer* out) const {
  std::lock_guard lock(mu_);
  out->U32(static_cast<uint32_t>(keys_.size()));
  for (const auto& [id, key] : keys_) {
    out->Bytes(id);
    out->Bytes(key);
  }
}

bool NodeIdentity::ReadKeys(Reader* in) {
  const uint32_t n = in->Count(8);
  std::map<std::string, std::string> keys;
  for (uint32_t i = 0; i < n; ++i) {
    std::string id = in->String();
    std::string key = in->String();
    if (!in->ok() || key.size() != kNodePublicKeyBytes) return false;
    keys[std::move(id)] = std::move(key);
  }
  if (!in->ok()) return false;
  std::lock_guard lock(mu_);
  keys_ = std::move(keys);
  return true;
}

}  // namespace aster::cluster
