//
// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_LAZY_TABLES_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_LAZY_TABLES_H_

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "googlesql/public/catalog.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/synchronization/mutex.h"
#include "backend/common/case.h"
#include "backend/query/queryable_table.h"
#include "backend/schema/catalog/table.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

// What a QueryableTable is built from.
struct TableSource {
  const Table* table = nullptr;
  bool is_synonym = false;
  bool is_pg_queue = false;
};

// Tables of a catalog, by case-insensitive name. Building a QueryableTable
// analyzes its column expressions, so each table is built when it is first
// looked up. Lookups are thread-safe.
class LazyTables {
 public:
  using Builder = std::function<std::unique_ptr<const QueryableTable>(
      const TableSource& source)>;

  explicit LazyTables(Builder builder) : builder_(std::move(builder)) {}

  const Builder& builder() const { return builder_; }

  // Replaces an earlier table of the same name. Must not be called once tables
  // are looked up.
  void Add(const std::string& name, TableSource source) {
    absl::MutexLock lock(mu_);
    entries_[name] = Entry{.source = source};
  }

  // Returns nullptr if there is no table of this name.
  const QueryableTable* Find(const std::string& name) const {
    TableSource source;
    {
      absl::MutexLock lock(mu_);
      auto it = entries_.find(name);
      if (it == entries_.end()) return nullptr;
      if (it->second.table != nullptr) return it->second.table.get();
      source = it->second.source;
    }
    // Analyzing the column expressions looks up names in the catalog again, so
    // the lock is not held here.
    std::unique_ptr<const QueryableTable> table = builder_(source);
    absl::MutexLock lock(mu_);
    Entry& entry = entries_.find(name)->second;
    if (entry.table == nullptr) entry.table = std::move(table);
    return entry.table.get();
  }

  // Builds and returns all tables.
  void GetTables(absl::flat_hash_set<const googlesql::Table*>* output) const {
    absl::flat_hash_set<std::string> names;
    {
      absl::MutexLock lock(mu_);
      for (const auto& [name, unused_entry] : entries_) names.insert(name);
    }
    for (const std::string& name : names) output->insert(Find(name));
  }

 private:
  struct Entry {
    TableSource source;
    std::unique_ptr<const QueryableTable> table;
  };

  const Builder builder_;
  mutable absl::Mutex mu_;
  mutable CaseInsensitiveStringMap<Entry> entries_ ABSL_GUARDED_BY(mu_);
};

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_LAZY_TABLES_H_
