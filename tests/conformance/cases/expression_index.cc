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

#include <cstdint>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "tests/conformance/common/database_test_base.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace {

using googlesql_base::testing::IsOkAndHolds;
using googlesql_base::testing::StatusIs;

// Upstream 1.5.59 accepts expression keys but leaves them out of the index
// data table: CreateIndexDataTable skips them, and the schema updater instead
// adds a hidden generated column _ExpressionIndex_<index>_<k> to the indexed
// table. Reads through such an index therefore return every row, ordered by the
// column keys alone, and a UNIQUE index enforces uniqueness over the column
// keys alone. An earlier build of this fork stored the expression values. The
// DISABLED_ tests below keep that behaviour's expectations; the enabled ones
// pin what upstream does now.

// Formats query or read results as one "a|b|c" string per row, so that gMock
// prints readable values on a mismatch.
template <typename Rows>
std::vector<std::string> Format(const Rows& rows) {
  if (!rows.ok()) {
    return {rows.status().ToString()};
  }
  std::vector<std::string> out;
  for (const auto& row : *rows) {
    std::vector<std::string> values;
    for (const auto& value : row.values()) {
      if (auto s = value.template get<std::string>(); s.ok()) {
        values.push_back(*s);
      } else if (auto i = value.template get<std::int64_t>(); i.ok()) {
        values.push_back(absl::StrCat(*i));
      } else if (auto b = value.template get<bool>(); b.ok()) {
        values.push_back(*b ? "true" : "false");
      } else {
        std::ostringstream os;
        os << value;
        values.push_back(os.str());
      }
    }
    out.push_back(absl::StrJoin(values, "|"));
  }
  return out;
}

using testing::ElementsAre;
using testing::HasSubstr;

class ExpressionIndexTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    return SetSchema({
        R"(CREATE TABLE Products (
          ScopeId INT64 NOT NULL,
          ProductId INT64 NOT NULL,
          Type STRING(MAX),
          Name STRING(MAX),
          ProtoData JSON,
          SemanticVersion INT64,
        ) PRIMARY KEY (ScopeId, ProductId))",
        R"(CREATE NULL_FILTERED INDEX ProductsByTracking
             ON Products(ScopeId, Type, JSON_VALUE(ProtoData, '$.7.10'))
             STORING (SemanticVersion))",
        R"(CREATE INDEX ProductsByLowerName
             ON Products(LOWER(Name), ProductId))",
    });
  }

  absl::Status InsertProduct(int64_t scope_id, int64_t product_id,
                             const std::string& type, const std::string& name,
                             const std::string& proto_data, int64_t version) {
    return Insert("Products",
                  {"ScopeId", "ProductId", "Type", "Name", "ProtoData",
                   "SemanticVersion"},
                  {scope_id, product_id, type, name, Json(proto_data),
                   version})
        .status();
  }
};

TEST_F(ExpressionIndexTest, IndexDataOmitsExpressionKeys) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Gamma", R"({"7":{"10":"t3"}})", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "alpha", R"({"7":{"10":"t1"}})", 2));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 3, "app", "Beta", R"({"7":{"11":"x"}})", 3));
  GOOGLESQL_ASSERT_OK(Insert("Products", {"ScopeId", "ProductId", "Type"},
                             {1, 4, "app"}));

  EXPECT_THAT(Format(ReadAllWithIndex("Products", "ProductsByTracking",
                                      {"ProductId", "SemanticVersion"})),
              ElementsAre("1|1", "2|2", "3|3", "4|NULL"));
  EXPECT_THAT(Format(ReadAllWithIndex("Products", "ProductsByLowerName",
                                      {"ProductId"})),
              ElementsAre("1", "2", "3", "4"));
}

TEST_F(ExpressionIndexTest, ForceIndexQueryReadsTheBaseTable) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Gamma", "{}", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "alpha", "{}", 2));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 3, "app", "Beta", "{}", 3));

  EXPECT_THAT(Query(R"(SELECT ProductId
                       FROM Products@{FORCE_INDEX=ProductsByLowerName}
                       WHERE LOWER(Name) = 'beta')"),
              IsOkAndHoldsRows({{3}}));
}

TEST_F(ExpressionIndexTest, UniqueIndexOnOnlyExpressionKeysAdmitsOneRow) {
  GOOGLESQL_ASSERT_OK(UpdateSchema({
      R"(CREATE UNIQUE INDEX ProductsByUniqueLowerName
           ON Products(LOWER(Name)))",
  }));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", "{}", 1));
  EXPECT_THAT(InsertProduct(1, 2, "app", "Beta", "{}", 2),
              StatusIs(absl::StatusCode::kAlreadyExists));
}

TEST_F(ExpressionIndexTest, PrintsHiddenColumnsInsteadOfExpressionKeys) {
  EXPECT_THAT(
      GetDatabaseDdl(),
      IsOkAndHolds(ElementsAre(
          "CREATE TABLE Products (\n"
          "  ScopeId INT64 NOT NULL,\n"
          "  ProductId INT64 NOT NULL,\n"
          "  Type STRING(MAX),\n"
          "  Name STRING(MAX),\n"
          "  ProtoData JSON,\n"
          "  SemanticVersion INT64,\n"
          "  _ExpressionIndex_ProductsByTracking_0 STRING(MAX) AS "
          "JSON_VALUE(ProtoData, '$.7.10') HIDDEN,\n"
          "  _ExpressionIndex_ProductsByLowerName_0 STRING(MAX) AS "
          "LOWER(Name) HIDDEN,\n"
          ") PRIMARY KEY(ScopeId, ProductId)",
          "CREATE INDEX ProductsByLowerName ON Products(ProductId)",
          "CREATE NULL_FILTERED INDEX ProductsByTracking ON "
          "Products(ScopeId, Type) STORING (SemanticVersion)")));
}

// A function-call key is printed as an unparenthesized generated column
// expression, which the DDL parser rejects.
TEST_F(ExpressionIndexTest, PrintedFunctionKeyDdlDoesNotReapply) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto ddl, GetDatabaseDdl());
  GOOGLESQL_ASSERT_OK(ResetDatabase());
  EXPECT_THAT(SetSchema(ddl),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Expecting '(' but found 'JSON_VALUE'")));
}

TEST_F(ExpressionIndexTest, InformationSchema) {
  EXPECT_THAT(
      Format(Query(R"(SELECT COLUMN_NAME, IFNULL(IS_NULLABLE, '-'), SPANNER_TYPE,
                             IS_GENERATED, IFNULL(GENERATION_EXPRESSION, '-'),
                             IFNULL(IS_STORED, '-'), IS_HIDDEN
                      FROM INFORMATION_SCHEMA.COLUMNS
                      WHERE TABLE_SCHEMA = '' AND TABLE_NAME = 'Products'
                      ORDER BY ORDINAL_POSITION)")),
      ElementsAre(
          "ScopeId|NO|INT64|NEVER|-|-|false",
          "ProductId|NO|INT64|NEVER|-|-|false",
          "Type|YES|STRING(MAX)|NEVER|-|-|false",
          "Name|YES|STRING(MAX)|NEVER|-|-|false",
          "ProtoData|YES|JSON|NEVER|-|-|false",
          "SemanticVersion|YES|INT64|NEVER|-|-|false",
          // The printer assumes a parenthesized expression and drops the
          // last character of these unparenthesized ones.
          "_ExpressionIndex_ProductsByTracking_0|YES|STRING(MAX)|ALWAYS|"
          "JSON_VALUE(ProtoData, '$.7.10'|NO|true",
          "_ExpressionIndex_ProductsByLowerName_0|YES|STRING(MAX)|ALWAYS|"
          "LOWER(Name|NO|true"));
  EXPECT_THAT(
      Format(Query(R"(SELECT INDEX_NAME, COLUMN_NAME,
                             IFNULL(CAST(ORDINAL_POSITION AS STRING), '-'),
                             IFNULL(COLUMN_ORDERING, '-'),
                             IFNULL(IS_NULLABLE, '-'), SPANNER_TYPE
                      FROM INFORMATION_SCHEMA.INDEX_COLUMNS
                      WHERE TABLE_SCHEMA = '' AND TABLE_NAME = 'Products'
                      ORDER BY INDEX_NAME, COLUMN_NAME)")),
      ElementsAre("PRIMARY_KEY|ProductId|2|ASC|NO|INT64",
                  "PRIMARY_KEY|ScopeId|1|ASC|NO|INT64",
                  "ProductsByLowerName|ProductId|1|ASC|NO|INT64",
                  "ProductsByTracking|ScopeId|1|ASC|NO|INT64",
                  "ProductsByTracking|SemanticVersion|-|-|YES|INT64",
                  "ProductsByTracking|Type|2|ASC|NO|STRING(MAX)"));
  EXPECT_THAT(
      Format(Query(R"(SELECT INDEX_NAME, INDEX_TYPE, IS_NULL_FILTERED
                      FROM INFORMATION_SCHEMA.INDEXES
                      WHERE TABLE_SCHEMA = '' AND TABLE_NAME = 'Products'
                      ORDER BY INDEX_NAME)")),
      ElementsAre("PRIMARY_KEY|PRIMARY_KEY|false",
                  "ProductsByLowerName|INDEX|false",
                  "ProductsByTracking|INDEX|true"));

  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", R"({"7":{"10":"t1"}})", 1));
  EXPECT_THAT(Format(Query("SELECT * FROM Products")),
              ElementsAre("1|1|app|Alpha|{\"7\":{\"10\":\"t1\"}}|1"));
  EXPECT_THAT(Format(Query(R"(SELECT _ExpressionIndex_ProductsByTracking_0,
                                     _ExpressionIndex_ProductsByLowerName_0
                              FROM Products)")),
              ElementsAre("t1|alpha"));
}

TEST_F(ExpressionIndexTest, DropIndexLeavesHiddenColumnBehind) {
  GOOGLESQL_ASSERT_OK(UpdateSchema({"DROP INDEX ProductsByLowerName"}));
  EXPECT_THAT(GetDatabaseDdl(),
              IsOkAndHolds(testing::Contains(
                  HasSubstr("_ExpressionIndex_ProductsByLowerName_0"))));
  EXPECT_THAT(UpdateSchema({R"(CREATE INDEX ProductsByLowerName
                                 ON Products(LOWER(Name), ProductId))"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Duplicate column name")));
}

TEST_F(ExpressionIndexTest, DISABLED_OrdersEntriesByExpressionValue) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Gamma", R"({"7":{"10":"t3"}})", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "alpha", R"({"7":{"10":"t1"}})", 2));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 3, "app", "Beta", R"({"7":{"10":"t2"}})", 3));

  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId", "SemanticVersion"}),
              IsOkAndHoldsRows({{2, 2}, {3, 3}, {1, 1}}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByLowerName",
                               {"ProductId"}),
              IsOkAndHoldsRows({{2}, {3}, {1}}));
}

TEST_F(ExpressionIndexTest, DISABLED_NullFilteredIndexSkipsNullExpressionValues) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", R"({"7":{"10":"t1"}})", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "Beta", R"({"7":{"11":"x"}})", 2));
  GOOGLESQL_ASSERT_OK(Insert("Products", {"ScopeId", "ProductId", "Type", "Name"},
                             {1, 3, "app", "Gamma"}));

  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({{1}}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByLowerName",
                               {"ProductId"}),
              IsOkAndHoldsRows({{1}, {2}, {3}}));
}

TEST_F(ExpressionIndexTest, DISABLED_UpdatesAndDeletesMaintainEntries) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", R"({"7":{"10":"t1"}})", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "Beta", R"({"7":{"10":"t2"}})", 2));

  GOOGLESQL_ASSERT_OK(Update("Products", {"ScopeId", "ProductId", "ProtoData"},
                             {1, 1, Json(R"({"7":{"10":"t9"}})")}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({{2}, {1}}));

  GOOGLESQL_ASSERT_OK(Update("Products", {"ScopeId", "ProductId", "SemanticVersion"},
                             {1, 2, 7}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId", "SemanticVersion"}),
              IsOkAndHoldsRows({{2, 7}, {1, 1}}));

  GOOGLESQL_ASSERT_OK(Update("Products", {"ScopeId", "ProductId", "ProtoData"},
                             {1, 2, Json("{}")}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({{1}}));

  GOOGLESQL_ASSERT_OK(Delete("Products", Key(1, 1)));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByLowerName",
                               {"ProductId"}),
              IsOkAndHoldsRows({{2}}));
}

TEST_F(ExpressionIndexTest, DISABLED_DmlMaintainsEntries) {
  GOOGLESQL_ASSERT_OK(CommitDml({SqlStatement(
      R"(INSERT INTO Products (ScopeId, ProductId, Type, Name, ProtoData)
         VALUES (1, 1, 'app', 'Alpha', JSON '{"7":{"10":"t1"}}'),
                (1, 2, 'app', 'Beta', JSON '{"7":{"10":"t0"}}'))")}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({{2}, {1}}));

  GOOGLESQL_ASSERT_OK(CommitDml({SqlStatement(
      R"(UPDATE Products SET ProtoData = JSON '{"7":{"10":"t5"}}'
         WHERE ProductId = 2)")}));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTracking",
                               {"ProductId"}),
              IsOkAndHoldsRows({{1}, {2}}));
}

TEST_F(ExpressionIndexTest, DISABLED_BackfillsExistingRows) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", R"({"7":{"10":"t2"}})", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, "app", "Beta", R"({"7":{"10":"t1"}})", 2));
  GOOGLESQL_ASSERT_OK(InsertProduct(2, 3, "app", "alpha", R"({"7":{"10":"t1"}})", 3));

  GOOGLESQL_ASSERT_OK(UpdateSchema({
      R"(CREATE INDEX ProductsByTrackingOnly
           ON Products(JSON_VALUE(ProtoData, '$.7.10'), ScopeId))",
  }));
  EXPECT_THAT(ReadAllWithIndex("Products", "ProductsByTrackingOnly",
                               {"ProductId"}),
              IsOkAndHoldsRows({{2}, {3}, {1}}));
}

TEST_F(ExpressionIndexTest,
       DISABLED_UniqueIndexEnforcesUniquenessOfExpressionValue) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, "app", "Alpha", "{}", 1));
  GOOGLESQL_ASSERT_OK(InsertProduct(2, 3, "app", "alpha", "{}", 3));

  EXPECT_THAT(UpdateSchema({
                  R"(CREATE UNIQUE INDEX ProductsByUniqueLowerName
                       ON Products(LOWER(Name)))",
              }),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  GOOGLESQL_ASSERT_OK(Delete("Products", Key(2, 3)));
  GOOGLESQL_ASSERT_OK(UpdateSchema({
      R"(CREATE UNIQUE INDEX ProductsByUniqueLowerName
           ON Products(LOWER(Name)))",
  }));
  EXPECT_THAT(InsertProduct(3, 4, "app", "ALPHA", "{}", 4),
              StatusIs(absl::StatusCode::kAlreadyExists));
  GOOGLESQL_EXPECT_OK(InsertProduct(3, 5, "app", "Beta", "{}", 5));
}

// Re-creating a database from its printed DDL must reproduce the same schema.
TEST_F(ExpressionIndexTest, DISABLED_PrintedDdlReappliesToFreshDatabase) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto ddl, GetDatabaseDdl());
  GOOGLESQL_ASSERT_OK(ResetDatabase());
  GOOGLESQL_ASSERT_OK(SetSchema(ddl));
  EXPECT_THAT(GetDatabaseDdl(), IsOkAndHolds(testing::ElementsAreArray(ddl)));
}

// An index that looks up products by a tracking id in their JSON data: a
// NULL_FILTERED index over a CASE expression that only yields a key for one
// product type.
class TrackingIdIndexTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    return SetSchema({
        "CREATE SCHEMA app",
        R"(CREATE TABLE app.product (
          scope_id INT64 NOT NULL,
          product_id INT64 NOT NULL,
          type STRING(MAX),
          proto_data JSON,
          semantic_version INT64,
        ) PRIMARY KEY (scope_id, product_id))",
        kIndexDdl,
    });
  }

  static constexpr char kIndexDdl[] =
      R"(CREATE NULL_FILTERED INDEX app.tracking_id_index
            ON app.product (scope_id, type, (CASE
                WHEN type = 'type.googleapis.com/example.proto.FormSubmission'
                THEN JSON_VALUE(proto_data, '$.7.10')
                ELSE NULL
            END)))";

  static constexpr char kSubmission[] =
      "type.googleapis.com/example.proto."
      "FormSubmission";
  static constexpr char kOther[] =
      "type.googleapis.com/example.proto.Other";

  absl::Status InsertProduct(int64_t scope_id, int64_t product_id,
                             const std::string& type,
                             const std::string& proto_data) {
    return Insert("app.product",
                  {"scope_id", "product_id", "type", "proto_data"},
                  {scope_id, product_id, type, Json(proto_data)})
        .status();
  }

  absl::Status InsertProducts() {
    for (const auto& [scope_id, product_id, type, proto_data] :
         std::vector<std::tuple<int64_t, int64_t, std::string, std::string>>{
             {1, 1, kSubmission, R"({"7":{"10":"t2"}})"},
             {1, 2, kSubmission, R"({"7":{"10":"t1"}})"},
             {1, 3, kOther, R"({"7":{"10":"t0"}})"},
             {1, 4, kSubmission, R"({"7":{"11":"x"}})"},
             {2, 5, kSubmission, R"({"7":{"10":"t1"}})"},
         }) {
      absl::Status status =
          InsertProduct(scope_id, product_id, type, proto_data);
      if (!status.ok()) {
        return status;
      }
    }
    return absl::OkStatus();
  }
};

TEST_F(TrackingIdIndexTest, IndexHoldsEveryRowInColumnKeyOrder) {
  GOOGLESQL_ASSERT_OK(InsertProducts());
  EXPECT_THAT(
      Format(ReadAllWithIndex("app.product",
                              "app.tracking_id_index",
                              {"scope_id", "product_id"})),
      ElementsAre("1|1", "1|2", "1|4", "1|3", "2|5"));
}

TEST_F(TrackingIdIndexTest, DISABLED_IndexesOnlySubmissionsWithTrackingId) {
  GOOGLESQL_ASSERT_OK(InsertProducts());
  EXPECT_THAT(ReadAllWithIndex("app.product", "app.tracking_id_index",
                               {"scope_id", "product_id"}),
              IsOkAndHoldsRows({{1, 2}, {1, 1}, {2, 5}}));

  // Changing the type of a product moves it in or out of the index.
  GOOGLESQL_ASSERT_OK(Update("app.product", {"scope_id", "product_id", "type"},
                             {1, 3, kSubmission}));
  GOOGLESQL_ASSERT_OK(Update("app.product", {"scope_id", "product_id", "type"},
                             {1, 1, kOther}));
  EXPECT_THAT(ReadAllWithIndex("app.product", "app.tracking_id_index",
                               {"scope_id", "product_id"}),
              IsOkAndHoldsRows({{1, 3}, {1, 2}, {2, 5}}));
}

TEST_F(TrackingIdIndexTest, QueriesTheKeyExpression) {
  GOOGLESQL_ASSERT_OK(InsertProducts());
  EXPECT_THAT(Query(R"(SELECT product_id FROM app.product
                       WHERE scope_id = 1
                         AND type = 'type.googleapis.com/example.proto.FormSubmission'
                         AND JSON_VALUE(proto_data, '$.7.10') = 't1')"),
              IsOkAndHoldsRows({{2}}));
}

// The query scans the index. The emulator accepts the hint on the
// null-filtered index because the predicate repeats the key expression.
TEST_F(TrackingIdIndexTest, ForceIndexWithRepeatedKeyExpression) {
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 1, kSubmission, R"({"7":{"10":"t2"}})"));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 2, kSubmission, R"({"7":{"10":"t1"}})"));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 3, kOther, R"({"7":{"10":"t1"}})"));
  GOOGLESQL_ASSERT_OK(InsertProduct(1, 4, kSubmission, R"({"7":{"10":"t3"}})"));

  constexpr char kTrackingId[] = R"(CASE
        WHEN type = 'type.googleapis.com/example.proto.FormSubmission'
        THEN JSON_VALUE(proto_data, '$.7.10')
        ELSE NULL
      END)";
  const std::string from =
      "FROM app.product@{FORCE_INDEX=`app.tracking_id_index`}\n";
  const std::string type_filter =
      "  AND type = 'type.googleapis.com/example.proto."
      "FormSubmission'\n";

  EXPECT_THAT(
      Query(absl::StrCat("SELECT product_id, ", kTrackingId,
                         " AS tracking_id\n", from, "WHERE scope_id = 1\n",
                         type_filter, "  AND ", kTrackingId,
                         " IS NOT NULL\n", "  AND ", kTrackingId,
                         " >= 't1'\n", "  AND ", kTrackingId, " < 't3'\n",
                         "ORDER BY tracking_id")),
      IsOkAndHoldsRows({{2, "t1"}, {1, "t2"}}));

  // Comparisons on the key expression prove it non-null without IS NOT NULL.
  EXPECT_THAT(
      Query(absl::StrCat("SELECT product_id\n", from, "WHERE scope_id = 1\n",
                         type_filter, "  AND ", kTrackingId, " = 't1'")),
      IsOkAndHoldsRows({{2}}));

  // Without a predicate on the key expression the null-filtered index may
  // omit rows, so the hint is rejected.
  EXPECT_THAT(Query(absl::StrCat("SELECT product_id\n", from,
                                 "WHERE scope_id = 1\n", type_filter)),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(TrackingIdIndexTest, PrintsHiddenColumnInsteadOfExpressionKey) {
  EXPECT_THAT(
      GetDatabaseDdl(),
      IsOkAndHolds(ElementsAre(
          "CREATE SCHEMA app",
          "CREATE TABLE app.product (\n"
          "  scope_id INT64 NOT NULL,\n"
          "  product_id INT64 NOT NULL,\n"
          "  type STRING(MAX),\n"
          "  proto_data JSON,\n"
          "  semantic_version INT64,\n"
          "  _ExpressionIndex_tracking_id_index_0 STRING(MAX) AS "
          "(CASE\n"
          "                WHEN type = 'type.googleapis.com/example."
          "proto.FormSubmission'\n"
          "                THEN JSON_VALUE(proto_data, '$.7.10')\n"
          "                ELSE NULL\n"
          "            END) HIDDEN,\n"
          ") PRIMARY KEY(scope_id, product_id)",
          "CREATE NULL_FILTERED INDEX app.tracking_id_index ON "
          "app.product(scope_id, type)")));
}

// The parenthesized CASE key prints as a parenthesized generated column, so
// the printed DDL re-applies and prints the same again. The re-created index
// has only the column keys, and the hidden column is no longer tied to it.
TEST_F(TrackingIdIndexTest, PrintedDdlReappliesToFreshDatabase) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto ddl, GetDatabaseDdl());
  GOOGLESQL_ASSERT_OK(ResetDatabase());
  GOOGLESQL_ASSERT_OK(SetSchema(ddl));
  EXPECT_THAT(GetDatabaseDdl(), IsOkAndHolds(testing::ElementsAreArray(ddl)));
}

// Migration runners re-issue CREATE INDEX IF NOT EXISTS on every run.
TEST_F(TrackingIdIndexTest, IfNotExistsIsIdempotent) {
  GOOGLESQL_EXPECT_OK(UpdateSchema({absl::StrCat(
      "CREATE NULL_FILTERED INDEX IF NOT EXISTS ",
      absl::string_view(kIndexDdl).substr(
          absl::string_view("CREATE NULL_FILTERED INDEX ").size()))}));
}

// DROP INDEX keeps the injected column, so the same CREATE INDEX fails.
TEST_F(TrackingIdIndexTest, DropAndRecreateFailsOnLeftoverHiddenColumn) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP INDEX app.tracking_id_index"}));
  EXPECT_THAT(UpdateSchema({kIndexDdl}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("Duplicate column name app.product._"
                                 "ExpressionIndex_tracking_id_"
                                 "index_0")));
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
