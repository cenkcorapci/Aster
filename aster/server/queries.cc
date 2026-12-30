// One mutex guards the map. Entries are on the heap, so that a running request
// can look at its flag without the lock.

#include "aster/server/queries.h"

#include <utility>

namespace aster {

QueryRegistry::Running::~Running() {
  std::unique_ptr<Entry> ended;  // freed without the lock
  std::lock_guard lock(registry_->mu_);
  const auto it = registry_->entries_.find(key_);
  ended = std::move(it->second);
  registry_->entries_.erase(it);
}

QueryRegistry::Running QueryRegistry::Begin(QueryInfo info, bool can_stop,
                                            bool part) {
  auto entry = std::make_unique<Entry>();
  entry->info = std::move(info);
  entry->begin = std::chrono::steady_clock::now();
  entry->part = part;
  entry->can_stop = can_stop;
  Entry* const added = entry.get();
  std::lock_guard lock(mu_);
  const uint64_t key = next_++;
  entries_.emplace_hint(entries_.end(), key, std::move(entry));
  return Running(this, key, added);
}

std::vector<QueryInfo> QueryRegistry::List(const std::string& client) const {
  const auto now = std::chrono::steady_clock::now();
  std::vector<QueryInfo> out;
  std::lock_guard lock(mu_);
  for (const auto& [_, entry] : entries_) {
    if (entry->part || (!client.empty() && entry->info.client != client)) {
      continue;
    }
    QueryInfo& info = out.emplace_back(entry->info);
    info.running_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                              entry->begin)
            .count());
  }
  return out;
}

size_t QueryRegistry::Stop(const std::string& id, const std::string& client) {
  size_t stopped = 0;
  std::lock_guard lock(mu_);
  for (const auto& [_, entry] : entries_) {
    if (!entry->can_stop) continue;
    if (id.empty() ? entry->info.client != client || client.empty()
                   : entry->info.id != id) {
      continue;
    }
    if (!entry->stop.exchange(true) && !entry->part) ++stopped;
  }
  return stopped;
}

}  // namespace aster
