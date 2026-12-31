#pragma once

// The key a cluster node proves itself with. The private key stays in
// NODEKEY in the data directory. Other nodes learn the public key after a
// greeting from that node is accepted. A shared cluster key alone does not
// show which node is speaking.

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "aster/cluster/wire.h"
#include "aster/core/status.h"

namespace aster::cluster {

inline constexpr size_t kNodeNonceBytes = 16;
inline constexpr size_t kNodeSeedBytes = 32;
inline constexpr size_t kNodePublicKeyBytes = 32;
inline constexpr size_t kNodeSecretKeyBytes = 64;
inline constexpr size_t kNodeSignatureBytes = 64;

// What a session greeting claims, after the shared key has been checked.
struct Greeting {
  std::string target;
  std::string from;
  std::string nonce;
  // Unix seconds. A greeting outside the allowed clock skew is refused.
  uint64_t time = 0;
  std::string address;
  std::string public_key;
  std::string signature;
};

class NodeIdentity {
 public:
  // Reads NODEKEY, or creates it with mode 0600. An existing key that others
  // can read is restricted to the owner before it is used.
  static Result<std::unique_ptr<NodeIdentity>> Open(
      const std::string& data_dir);
  // A key that is not written down, for a test that greets a node.
  static Result<std::unique_ptr<NodeIdentity>> Ephemeral();

  const std::string& public_key() const { return public_key_; }

  // Signs `message`. Empty if the key cannot sign.
  std::string Sign(std::string_view message) const;
  static bool Verify(std::string_view public_key, std::string_view message,
                     std::string_view signature);

  // Empty if the system cannot give random bytes.
  std::string FreshNonce();
  // Remembers a nonce this node put in a greeting. `target` is the node the
  // greeting named, or the address that was dialled when the id is not known.
  void Remember(std::string_view nonce, std::string_view target);
  // True once, and only if this node sent that nonce to `confirmer` or to a
  // seed address.
  bool Confirm(std::string_view nonce, std::string_view confirmer);
  // Records a nonce from a greeting this node accepted. False if it was
  // already used, if too many nonces are still remembered, or if a caller
  // that is not a member is greeting faster than the join limit. `keep` is
  // a greeting from a member. A nonce still inside the window is not
  // forgotten: that greeting could be replayed.
  bool AcceptNonce(std::string_view nonce, bool keep);

  std::string Known(const std::string& id) const;
  // True if the stored key changed.
  bool RememberKey(const std::string& id, std::string_view public_key);
  // Drops the key stored for an id that is no longer a member.
  void ForgetKey(const std::string& id);
  std::vector<std::string> KnownIds() const;
  void WriteKeys(Writer* out) const;
  bool ReadKeys(Reader* in);

 private:
  NodeIdentity() = default;
  Status Generate();

  std::string seed_;
  std::string secret_key_;
  std::string public_key_;

  mutable std::mutex mu_;
  struct Pending {
    std::string target;
    std::chrono::steady_clock::time_point until;
  };
  std::map<std::string, Pending, std::less<>> pending_;
  struct Seen {
    // Unix seconds. Wall time, so a restart still refuses the greeting.
    uint64_t until = 0;
  };
  std::map<std::string, Seen, std::less<>> seen_;
  // Empty when the key is not written down. Otherwise the accepted nonces.
  std::string seen_path_;
  Status LoadSeen();
  Status SaveSeen() const;
  std::map<std::string, std::string> keys_;
  double join_tokens_ = 0;
  std::chrono::steady_clock::time_point join_tokens_at_{};
};

// The bytes a greeting signs. The shared key is not among them.
std::string GreetingMessage(uint32_t protocol, const Greeting& greeting);

}  // namespace aster::cluster
