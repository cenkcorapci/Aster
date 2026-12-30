#pragma once

// The operations of the Thrift service in aster.thrift, on top of any
// CollectionStore. It covers less than the HTTP API: a single unnamed vector
// per document, and no columns.

#include <memory>

#include "Aster.h"
#include "aster/server/catalog.h"

namespace aster {
namespace rpc {

// AsterIf implementation backed by a CollectionStore, which must outlive it.
// Called from several threads at once. Failed operations throw AsterError with
// the StatusCode as its code.
class AsterHandler : public AsterIf {
 public:
  explicit AsterHandler(CollectionStore* catalog);

  void createCollection(const std::string& name) override;
  void configureCollection(const CollectionConfig& config) override;
  void dropCollection(const std::string& name) override;
  void updateCollection(CollectionDescription& _return, const std::string& name,
                        const CollectionUpdate& changes) override;
  void describeCollection(CollectionDescription& _return,
                          const std::string& name) override;
  void upsert(const std::string& collection, const Document& doc,
              const ConsistencyLevel::type consistency) override;
  void get(Document& _return, const std::string& collection,
           const std::string& id,
           const ConsistencyLevel::type consistency) override;
  void remove(const std::string& collection, const std::string& id,
              const ConsistencyLevel::type consistency) override;
  void search(SearchResponse& _return, const SearchRequest& req) override;

 private:
  CollectionStore* catalog_;
};

}  // namespace rpc
}  // namespace aster
