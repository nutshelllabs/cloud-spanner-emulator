//
// Copyright 2020 Google LLC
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

#include "backend/query/queryable_table.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "googlesql/public/analyzer.h"
#include "googlesql/public/analyzer_options.h"
#include "googlesql/public/analyzer_output.h"
#include "googlesql/public/catalog.h"
#include "googlesql/public/evaluator_table_iterator.h"
#include "googlesql/public/types/type.h"
#include "googlesql/public/types/type_factory.h"
#include "googlesql/public/value.h"
#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"  //
#include "absl/types/span.h"
#include "backend/access/read.h"
#include "backend/datamodel/key.h"
#include "backend/datamodel/key_range.h"
#include "backend/datamodel/key_set.h"
#include "backend/query/queryable_column.h"
#include "backend/schema/catalog/column.h"
#include "backend/schema/catalog/index.h"
#include "common/config.h"
#include "common/constants.h"
#include "common/feature_flags.h"
#include "googlesql/base/ret_check.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

// An implementation of EvaluatorTableIterator which wraps a RowCursor.
//
// Used by QueryableTable::CreateEvaluatorTableIterator.
class RowCursorEvaluatorTableIterator
    : public googlesql::EvaluatorTableIterator {
 public:
  explicit RowCursorEvaluatorTableIterator(std::unique_ptr<RowCursor> cursor)
      : cursor_(std::move(cursor)) {
    values_.reserve(cursor_->NumColumns());
    for (int i = 0; i < cursor_->NumColumns(); ++i) {
      values_.push_back(googlesql::values::Null(cursor_->ColumnType(i)));
    }
  }

  int NumColumns() const override { return cursor_->NumColumns(); }

  std::string GetColumnName(int i) const override {
    return cursor_->ColumnName(i);
  }

  const googlesql::Type* GetColumnType(int i) const override {
    return cursor_->ColumnType(i);
  }

  bool NextRow() override {
    if (cursor_->Next()) {
      for (int i = 0; i < cursor_->NumColumns(); ++i) {
        values_[i] = cursor_->ColumnValue(i);
      }
      return true;
    } else {
      return false;
    }
  }

  const googlesql::Value& GetValue(int i) const override { return values_[i]; }

  absl::Status Status() const override { return cursor_->Status(); }

  // Cancel is best-effort and not required.
  absl::Status Cancel() override { return absl::OkStatus(); }

 private:
  // The wrapped RowCursor.
  std::unique_ptr<RowCursor> cursor_;

  // Values of the current row. EvaluatorTableIterator::GetValue need to return
  // a reference so we need to buffer the values instead of simply delegate to
  // RowCursor::ColumnValue.
  std::vector<googlesql::Value> values_;
};

namespace {

// The most keys a scan is narrowed to. A filter that would pass this is left
// out, and the read stays as wide as the filters before it made it.
constexpr size_t kMaxKeysFromFilters = 10000;

// Whether type is one whose SQL equality is the equality of key values, so
// that a filter value can stand in for a key column value.
bool IsKeyFilterableType(const googlesql::Type* type) {
  return type->IsInt64() || type->IsString() || type->IsBytes() ||
         type->IsBool() || type->IsDate() || type->IsTimestamp();
}

using ColumnFilterMap =
    absl::flat_hash_map<int, std::unique_ptr<googlesql::ColumnFilter>>;

// The longest IN list each row is checked against while scanning.
constexpr size_t kMaxListCheckedPerRow = 16;

struct KeyColumnInScan {
  // Among the columns the scan reads.
  int position;
  bool is_descending;
};

// The primary key or a secondary index of the scanned table.
struct AccessPath {
  // Empty for the primary key.
  std::string index;
  // The key columns in key order up to the first one the scan does not read or
  // whose type is not key filterable.
  std::vector<KeyColumnInScan> leading_columns;
  // Scan positions of the nullable columns whose nulls the index leaves out.
  std::vector<int> null_filtered_positions;
};

struct NarrowedKeys {
  KeySet key_set;
  int pinned_columns = 0;
  bool has_range = false;
};

bool HasType(const googlesql::Value& value, const googlesql::Type* type) {
  return value.type()->Equals(type);
}

bool HasUsableBounds(const googlesql::ColumnFilter& filter,
                     const googlesql::Type* type) {
  const googlesql::Value& lower = filter.lower_bound();
  const googlesql::Value& upper = filter.upper_bound();
  return (lower.is_valid() || upper.is_valid()) &&
         (!lower.is_valid() || HasType(lower, type)) &&
         (!upper.is_valid() || HasType(upper, type));
}

// The keys of 'path' that rows passing 'filters' can have: equality and IN
// filters on its leading columns, and a range on the column after them.
NarrowedKeys NarrowKeys(const AccessPath& path, const ColumnFilterMap& filters,
                        absl::Span<const googlesql::Type* const> column_types) {
  NarrowedKeys narrowed;
  std::vector<Key> prefixes = {Key()};
  // In key order. Invalid when open.
  googlesql::Value range_start, range_end;
  for (const KeyColumnInScan& key_column : path.leading_columns) {
    auto it = filters.find(key_column.position);
    if (it == filters.end()) {
      break;
    }
    const googlesql::ColumnFilter& filter = *it->second;
    const googlesql::Type* column_type = column_types[key_column.position];
    if (filter.kind() == googlesql::ColumnFilter::kRange) {
      if (HasUsableBounds(filter, column_type)) {
        range_start = key_column.is_descending ? filter.upper_bound()
                                               : filter.lower_bound();
        range_end = key_column.is_descending ? filter.lower_bound()
                                             : filter.upper_bound();
        narrowed.has_range = true;
      }
      break;
    }
    if (filter.kind() != googlesql::ColumnFilter::kInList) {
      break;
    }
    const std::vector<googlesql::Value>& wanted = filter.in_list();
    // Only for values of the column's own type: else left to the evaluator.
    if (!absl::c_all_of(wanted,
                        [column_type](const googlesql::Value& value) {
                          return HasType(value, column_type);
                        }) ||
        wanted.size() > kMaxKeysFromFilters / prefixes.size()) {
      break;
    }
    std::vector<Key> extended;
    extended.reserve(prefixes.size() * wanted.size());
    for (const Key& prefix : prefixes) {
      for (const googlesql::Value& value : wanted) {
        Key key = prefix;
        key.AddColumn(value);
        extended.push_back(std::move(key));
      }
    }
    prefixes = std::move(extended);
    ++narrowed.pinned_columns;
    // An empty list is a filter no row passes: no later filter can narrow the
    // read any further.
    if (prefixes.empty()) {
      break;
    }
  }
  if (narrowed.pinned_columns == 0 && !narrowed.has_range) {
    narrowed.key_set = KeySet::All();
    return narrowed;
  }
  for (const Key& prefix : prefixes) {
    Key start = prefix;
    Key end = prefix;
    if (range_start.is_valid()) {
      start.AddColumn(range_start);
    }
    if (range_end.is_valid()) {
      end.AddColumn(range_end);
    }
    narrowed.key_set.AddRange(KeyRange::ClosedOpen(start, end.ToPrefixLimit()));
  }
  return narrowed;
}

}  // namespace

// An EvaluatorTableIterator that reads when its first row is asked for, so
// that the filters the evaluator offers before then can narrow the read from
// the whole table to the primary or index keys that can match, and drop the
// other rows before anything is computed from them.
//
// The evaluator applies every filter again to the rows it is given, so a filter
// left unused costs a wider read and never a wrong result.
class KeyFilteredTableIterator : public googlesql::EvaluatorTableIterator {
 public:
  // The first of 'paths' is the primary key, made up of 'primary_key'.
  KeyFilteredTableIterator(RowReader* reader, ReadArg read_arg,
                           std::vector<const googlesql::Type*> column_types,
                           std::vector<std::string> primary_key,
                           std::vector<AccessPath> paths)
      : reader_(reader),
        read_arg_(std::move(read_arg)),
        column_types_(std::move(column_types)),
        primary_key_(std::move(primary_key)),
        paths_(std::move(paths)) {}

  int NumColumns() const override {
    return static_cast<int>(read_arg_.columns.size());
  }

  std::string GetColumnName(int i) const override {
    return read_arg_.columns[i];
  }

  const googlesql::Type* GetColumnType(int i) const override {
    return column_types_[i];
  }

  absl::Status SetColumnFilterMap(ColumnFilterMap filter_map) override {
    NarrowedKeys best;
    best.key_set = KeySet::All();
    for (const AccessPath& path : paths_) {
      if (!absl::c_all_of(path.null_filtered_positions, [&](int position) {
            return filter_map.contains(position);
          })) {
        continue;
      }
      NarrowedKeys narrowed = NarrowKeys(path, filter_map, column_types_);
      if (std::make_pair(narrowed.pinned_columns, narrowed.has_range) >
          std::make_pair(best.pinned_columns, best.has_range)) {
        best = std::move(narrowed);
        index_ = path.index;
      }
    }
    read_arg_.key_set = std::move(best.key_set);

    for (auto& [position, filter] : filter_map) {
      const googlesql::Type* type = column_types_[position];
      if (!IsKeyFilterableType(type)) {
        continue;
      }
      const bool usable =
          filter->kind() == googlesql::ColumnFilter::kRange
              ? HasUsableBounds(*filter, type)
              : filter->kind() == googlesql::ColumnFilter::kInList &&
                    filter->in_list().size() <= kMaxListCheckedPerRow &&
                    absl::c_all_of(filter->in_list(),
                                   [type](const googlesql::Value& value) {
                                     return HasType(value, type);
                                   });
      if (usable) {
        row_filters_.emplace_back(position, std::move(filter));
      }
    }
    return absl::OkStatus();
  }

  bool NextRow() override {
    if (rows_ == nullptr) {
      read_status_ = ReadRows();
      if (!read_status_.ok()) {
        return false;
      }
    }
    while (rows_->NextRow()) {
      if (PassesRowFilters()) {
        return true;
      }
    }
    return false;
  }

  const googlesql::Value& GetValue(int i) const override {
    return rows_->GetValue(i);
  }

  absl::Status Status() const override {
    return rows_ == nullptr ? read_status_ : rows_->Status();
  }

  // Cancel is best-effort and not required.
  absl::Status Cancel() override { return absl::OkStatus(); }

 private:
  absl::Status ReadRows() {
    if (!index_.empty()) {
      ReadArg index_arg = read_arg_;
      index_arg.index = index_;
      index_arg.columns = primary_key_;
      index_arg.lock_indexed_table = true;
      std::unique_ptr<RowCursor> entries;
      GOOGLESQL_RETURN_IF_ERROR(reader_->Read(index_arg, &entries));
      KeySet key_set;
      while (entries->Next()) {
        Key key;
        for (int i = 0; i < entries->NumColumns(); ++i) {
          key.AddColumn(entries->ColumnValue(i));
        }
        key_set.AddKey(key);
      }
      GOOGLESQL_RETURN_IF_ERROR(entries->Status());
      read_arg_.key_set = std::move(key_set);
    }
    std::unique_ptr<RowCursor> cursor;
    GOOGLESQL_RETURN_IF_ERROR(reader_->Read(read_arg_, &cursor));
    rows_ =
        std::make_unique<RowCursorEvaluatorTableIterator>(std::move(cursor));
    return absl::OkStatus();
  }

  bool PassesRowFilters() const {
    return absl::c_all_of(row_filters_, [this](const auto& row_filter) {
      const googlesql::Value& value = rows_->GetValue(row_filter.first);
      const googlesql::ColumnFilter& filter = *row_filter.second;
      if (value.is_null()) {
        return false;
      }
      if (filter.kind() == googlesql::ColumnFilter::kInList) {
        return absl::c_any_of(filter.in_list(),
                              [&value](const googlesql::Value& wanted) {
                                return value.Equals(wanted);
                              });
      }
      return !(filter.lower_bound().is_valid() &&
               value.LessThan(filter.lower_bound())) &&
             !(filter.upper_bound().is_valid() &&
               filter.upper_bound().LessThan(value));
    });
  }

  RowReader* reader_;

  // What is read, its key set narrowed by SetColumnFilterMap.
  ReadArg read_arg_;

  std::vector<const googlesql::Type*> column_types_;

  std::vector<std::string> primary_key_;

  std::vector<AccessPath> paths_;

  // The index whose keys 'read_arg_' holds until the read. Empty for the
  // primary key.
  std::string index_;

  // By scan position.
  std::vector<std::pair<int, std::unique_ptr<googlesql::ColumnFilter>>>
      row_filters_;

  // The rows, once the read has been made.
  std::unique_ptr<RowCursorEvaluatorTableIterator> rows_;

  absl::Status read_status_;
};

absl::StatusOr<std::unique_ptr<const googlesql::AnalyzerOutput>>
QueryableTable::AnalyzeColumnExpression(
    const Column* column, googlesql::TypeFactory* type_factory,
    googlesql::Catalog* catalog,
    const std::optional<const googlesql::AnalyzerOptions>& opt_options) const {
  std::unique_ptr<const googlesql::AnalyzerOutput> output = nullptr;
  bool enable_generated_pk =
      EmulatorFeatureFlags::instance().flags().enable_generated_pk;
  bool is_generated_column = enable_generated_pk && column->is_generated();
  if (opt_options.has_value() &&
      (column->has_default_value() || (is_generated_column))) {
    googlesql::AnalyzerOptions options = opt_options.value();
    if (is_generated_column) {
      for (const Column* dep : column->dependent_columns()) {
        GOOGLESQL_RETURN_IF_ERROR(
            options.AddExpressionColumn(dep->Name(), dep->GetType()))
            << "Failed to add dependent column " << dep->Name()
            << " for generated column : " << column->FullName();
      }
    }
    std::string expression_type = "default";
    if (is_generated_column) {
      expression_type = "generated";
    }
    GOOGLESQL_RETURN_IF_ERROR(googlesql::AnalyzeExpressionForAssignmentToType(
        column->expression().value(), options, catalog, type_factory,
        column->GetType(), &output))
        << "Failed to analyze " << expression_type << " expression for column "
        << column->FullName();
  }
  return std::move(output);
}

QueryableTable::QueryableTable(
    const backend::Table* table, RowReader* reader,
    std::optional<const googlesql::AnalyzerOptions> opt_options,
    googlesql::Catalog* catalog, googlesql::TypeFactory* type_factory,
    bool is_synonym, bool is_pg)
    : is_synonym_(is_synonym), wrapped_table_(table), reader_(reader) {
  bool enable_generated_pk =
      EmulatorFeatureFlags::instance().flags().enable_generated_pk;
  for (const auto* column : table->columns()) {
    absl::StatusOr<std::unique_ptr<const googlesql::AnalyzerOutput>>
        analyzer_output =
            AnalyzeColumnExpression(column, type_factory, catalog, opt_options);
    ABSL_CHECK_OK(analyzer_output.status());  // Crash OK
    std::unique_ptr<const googlesql::AnalyzerOutput> output =
        std::move(analyzer_output.value());
    bool is_generated_column = enable_generated_pk && column->is_generated();
    if (is_pg && table->owner_queue() != nullptr &&
        column->Name() == kQueueDeliverTime) {
      // In PostgreSQL dialect, expose snake_case `deliver_time` in `SELECT *`
      // and also register PascalCase `"DeliverTime"` as a pseudo-column.
      columns_.push_back(std::make_unique<const QueryableColumn>(
          column, /*output=*/nullptr, std::nullopt,
          std::string(kQueuePgDeliverTime), /*is_pseudo_column=*/false));
      columns_.push_back(std::make_unique<const QueryableColumn>(
          column, /*output=*/nullptr, std::nullopt,
          std::string(kQueueDeliverTime), /*is_pseudo_column=*/true));
      continue;
    }
    if (column->has_default_value() || (is_generated_column)) {
      googlesql::Column::ExpressionAttributes::ExpressionKind expression_kind =
          googlesql::Column::ExpressionAttributes::ExpressionKind::DEFAULT;
      if (is_generated_column) {
        expression_kind =
            googlesql::Column::ExpressionAttributes::ExpressionKind::GENERATED;
      }
      googlesql::Column::ExpressionAttributes expression_attributes =
          googlesql::Column::ExpressionAttributes(expression_kind,
                                                  column->expression().value(),
                                                  output->resolved_expr());
      columns_.push_back(std::make_unique<const QueryableColumn>(
          column, std::move(output),
          std::make_optional(expression_attributes)));
    } else {
      columns_.push_back(std::make_unique<const QueryableColumn>(
          column, std::move(output), std::nullopt));
    }
  }

  // Populate primary_key_column_indexes_.
  for (const auto& key_column : table->primary_key()) {
    for (int i = 0; i < wrapped_table_->columns().size(); ++i) {
      if (key_column->column() == wrapped_table_->columns()[i]) {
        primary_key_column_indexes_.push_back(i);
        break;
      }
    }
  }
}

absl::StatusOr<std::unique_ptr<googlesql::EvaluatorTableIterator>>
QueryableTable::CreateEvaluatorTableIterator(
    absl::Span<const int> column_idxs) const {
  GOOGLESQL_RET_CHECK_NE(reader_, nullptr);

  std::vector<std::string> column_names;
  for (int idx : column_idxs) {
    column_names.push_back(columns_[idx]->wrapped_column()->Name());
  }

  ReadArg read_arg;
  read_arg.table = FullName();
  read_arg.key_set = KeySet::All();
  read_arg.columns = column_names;
  // Pending commit timestamp restrictions for queries are implemented in
  // QueryValidator so we do not need enforcement during the read here.
  // Furthermore, without enabling this certain internal reads issued by the
  // GoogleSQL reference implementation will be rejected.
  read_arg.allow_pending_commit_timestamps = true;

  // If current table is a change stream internal data/partition table, change
  // the read arg to access internal tables directly.
  if (wrapped_table_->owner_change_stream() != nullptr) {
    absl::string_view change_stream_name = read_arg.table;
    if (absl::StartsWith(read_arg.table, kChangeStreamPartitionTablePrefix)) {
      absl::ConsumePrefix(&change_stream_name,
                          kChangeStreamPartitionTablePrefix);
      read_arg.change_stream_for_partition_table = change_stream_name;
    } else {
      absl::ConsumePrefix(&change_stream_name, kChangeStreamDataTablePrefix);
      read_arg.change_stream_for_data_table = change_stream_name;
    }
  }

  // Only tables whose googlesql columns mirror the backend columns one to one
  // qualify, as primary_key_column_indexes_ is in terms of the latter.
  if (config::disable_query_key_filter_pushdown() || column_idxs.empty() ||
      columns_.size() != wrapped_table_->columns().size() ||
      primary_key_column_indexes_.size() !=
          wrapped_table_->primary_key().size()) {
    std::unique_ptr<RowCursor> cursor;
    GOOGLESQL_RETURN_IF_ERROR(reader_->Read(read_arg, &cursor));
    return std::make_unique<RowCursorEvaluatorTableIterator>(std::move(cursor));
  }

  std::vector<const googlesql::Type*> column_types;
  absl::flat_hash_map<const Column*, int> scan_positions;
  for (int i = 0; i < column_idxs.size(); ++i) {
    column_types.push_back(GetColumn(column_idxs[i])->GetType());
    scan_positions.try_emplace(columns_[column_idxs[i]]->wrapped_column(), i);
  }
  // 'key_columns' of an index refer to its own table, whose columns point back
  // to the ones of this table.
  auto leading_columns = [&](absl::Span<const KeyColumn* const> key_columns,
                             bool of_index) {
    std::vector<KeyColumnInScan> leading;
    for (const KeyColumn* key_column : key_columns) {
      const Column* column = of_index ? key_column->column()->source_column()
                                      : key_column->column();
      auto scanned = scan_positions.find(column);
      if (scanned == scan_positions.end() || column->has_changed_type() ||
          !IsKeyFilterableType(column->GetType())) {
        break;
      }
      leading.push_back({.position = scanned->second,
                         .is_descending = key_column->is_descending()});
    }
    return leading;
  };

  std::vector<std::string> primary_key;
  for (const KeyColumn* key_column : wrapped_table_->primary_key()) {
    primary_key.push_back(key_column->column()->Name());
  }
  std::vector<AccessPath> paths;
  paths.push_back({.leading_columns = leading_columns(
                       wrapped_table_->primary_key(), /*of_index=*/false)});
  for (const Index* index : wrapped_table_->indexes()) {
    if (index->is_search_index() || index->is_vector_index() ||
        index->has_lost_null_filter()) {
      continue;
    }
    // A change of type leaves old values in the keys. They do not compare with
    // new ones, so entries can be lost. These keys end with the primary key of
    // this table, by which the rows found in the index are read.
    if (absl::c_any_of(index->index_data_table()->primary_key(),
                       [](const KeyColumn* key_column) {
                         return key_column->column()
                             ->source_column()
                             ->has_changed_type();
                       })) {
      continue;
    }
    std::vector<const Column*> null_filtered;
    if (index->is_null_filtered()) {
      for (const KeyColumn* key_column : index->key_columns()) {
        null_filtered.push_back(key_column->column()->source_column());
      }
    } else {
      for (const Column* column : index->null_filtered_columns()) {
        null_filtered.push_back(column->source_column());
      }
    }
    AccessPath path = {
        .index = index->Name(),
        .leading_columns =
            leading_columns(index->key_columns(), /*of_index=*/true)};
    bool covers_scan = !path.leading_columns.empty();
    for (const Column* column : null_filtered) {
      if (column != nullptr && !column->is_nullable()) {
        continue;
      }
      auto scanned = scan_positions.find(column);
      if (scanned == scan_positions.end()) {
        covers_scan = false;
        break;
      }
      path.null_filtered_positions.push_back(scanned->second);
    }
    if (covers_scan) {
      paths.push_back(std::move(path));
    }
  }
  return std::make_unique<KeyFilteredTableIterator>(
      reader_, std::move(read_arg), std::move(column_types),
      std::move(primary_key), std::move(paths));
}

const googlesql::Column* QueryableTable::FindColumnByName(
    const std::string& name) const {
  if (name.empty()) {
    return nullptr;
  }
  for (const auto& column : columns_) {
    if (absl::EqualsIgnoreCase(column->Name(), name)) {
      return column.get();
    }
  }
  return nullptr;
}

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
