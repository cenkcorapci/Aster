#include "aster/cluster/identity.h"

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>

#include "aster/storage/atomic_file.h"

extern "C" {
#include "aster/cluster/ed25519/ed25519.h"
}

namespace aster::cluster {
namespace {

void FillRandom(unsigned char* out, size_t size) {
  while (size > 0) {
    const size_t chunk = size > 256 ? 256 : size;
    if (::getentropy(out, chunk) != 0) continue;
    out += chunk;
    size -= chunk;
  }
}

constexpr auto kNonceLife = std::chrono::seconds(10);
// A greeting may be an hour off, the same skew the rest of the cluster
// allows. The nonce stays remembered for twice that, so a replay is refused
// for as long as the greeting's time would still be accepted.
constexpr auto kSeenLife = std::chrono::hours(2);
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
  FillRandom(seed, sizeof seed);
  ed25519_create_keypair(public_key, secret_key, seed);
  public_key_.assign(reinterpret_cast<char*>(public_key), kNodePublicKeyBytes);
  secret_key_.assign(reinterpret_cast<char*>(secret_key), kNodeSecretKeyBytes);
  seed_.assign(reinterpret_cast<char*>(seed), kNodeSeedBytes);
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
    return identity;
  }
  if (auto st = identity->Generate(); !st.ok()) return st;
  if (auto st = WriteFileAtomic(path, identity->seed_, /*sync=*/true);
      !st.ok()) {
    return st;
  }
  if (::chmod(path.c_str(), 0600) != 0) {
    return Status::IoError("cannot restrict " + path);
  }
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
  FillRandom(reinterpret_cast<unsigned char*>(nonce.data()), nonce.size());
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
  const auto now = std::chrono::steady_clock::now();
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
      join_tokens_at_ = now;
    }
    const double elapsed =
        std::chrono::duration<double>(now - join_tokens_at_).count();
    join_tokens_ = std::min(kJoinGreetingBurst,
                            join_tokens_ + elapsed * kJoinGreetingsPerSecond);
    join_tokens_at_ = now;
    if (join_tokens_ < 1) return false;
    join_tokens_ -= 1;
  }
  if (seen_.size() >= kMaxSeen) return false;
  seen_[std::string(nonce)] = Seen{now + kSeenLife};
  return true;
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
