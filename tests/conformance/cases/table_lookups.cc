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

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "tests/conformance/common/database_test_base.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace {

using ::googlesql_base::testing::StatusIs;
using ::testing::HasSubstr;

// A query builds only the tables it names. These tests check that names still
// resolve to the right table of the right schema version.
class TableLookupsTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    GOOGLESQL_RETURN_IF_ERROR(SetSchema({
        "CREATE SCHEMA app",
        "CREATE TABLE Items (Id INT64 NOT NULL, "
        "Name STRING(MAX) DEFAULT ('unnamed'), "
        "Upper STRING(MAX) AS (UPPER(Name)) STORED, "
        "SYNONYM (Things)) PRIMARY KEY (Id)",
        "CREATE TABLE app.Items (Id INT64 NOT NULL, "
        "Kind STRING(MAX) DEFAULT ('app')) PRIMARY KEY (Id)",
        "CREATE VIEW app.ItemNames SQL SECURITY INVOKER AS "
        "SELECT i.Id, i.Upper FROM Items i",
    }));
    return CommitDml({SqlStatement("INSERT INTO Items (Id) VALUES (1)"),
                      SqlStatement("INSERT INTO app.Items (Id) VALUES (2)")})
        .status();
  }

  absl::StatusOr<std::vector<ValueRow>> QueryAt(Timestamp timestamp,
                                                const std::string& sql) {
    return QuerySingleUseTransaction(
        Transaction::SingleUseOptions(
            Transaction::ReadOnlyOptions(timestamp)),
        SqlStatement(sql));
  }
};

TEST_F(TableLookupsTest, NamesAreFoundInAnyCase) {
  EXPECT_THAT(Query("SELECT id, NAME, upper FROM iTEMS"),
              IsOkAndHoldsRows({{1, "unnamed", "UNNAMED"}}));
  EXPECT_THAT(Query("SELECT Id, Name FROM THINGS"),
              IsOkAndHoldsRows({{1, "unnamed"}}));
  EXPECT_THAT(Query("SELECT Id, Kind FROM APP.items"),
              IsOkAndHoldsRows({{2, "app"}}));
  EXPECT_THAT(Query("SELECT Id, Upper FROM App.ITEMNAMES"),
              IsOkAndHoldsRows({{1, "UNNAMED"}}));
}

TEST_F(TableLookupsTest, UnknownNamesAreReported) {
  EXPECT_THAT(Query("SELECT * FROM Item"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Table not found: Item [at 1:15]")));
  EXPECT_THAT(Query("SELECT * FROM app.Item"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Table not found: app.Item [at 1:15]")));
  EXPECT_THAT(Query("SELECT * FROM other.Items"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Table not found: other.Items [at 1:15]")));
  EXPECT_THAT(
      Query("SELECT Nam FROM Items"),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Unrecognized name: Nam; Did you mean Name?")));
}

TEST_F(TableLookupsTest, AllTablesAreListed) {
  EXPECT_THAT(Query("SELECT table_schema, table_name "
                    "FROM information_schema.tables "
                    "WHERE table_schema IN ('', 'app') ORDER BY 1, 2"),
              IsOkAndHoldsRows(
                  {{"", "Items"}, {"app", "ItemNames"}, {"app", "Items"}}));
}

TEST_F(TableLookupsTest, ATableRecreatedInOneChangeReplacesTheOldOne) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto commit, CommitDml({"INSERT INTO app.Items (Id) VALUES (3)"}));
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP TABLE app.Items",
                    "CREATE TABLE app.Items (Id INT64 NOT NULL, "
                    "Note STRING(MAX) DEFAULT ('new')) PRIMARY KEY (Id)"})
          .status());
  EXPECT_THAT(Query("SELECT * FROM app.Items"), IsOkAndHoldsRows({}));
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO app.Items (Id) VALUES (4)"}).status());
  EXPECT_THAT(Query("SELECT Id, Note FROM app.Items"),
              IsOkAndHoldsRows({{4, "new"}}));
  EXPECT_THAT(Query("SELECT Kind FROM app.Items"),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Unrecognized name: Kind")));

  // The old timestamp still sees the old table.
  EXPECT_THAT(QueryAt(commit.commit_timestamp,
                      "SELECT Id, Kind FROM app.Items ORDER BY Id"),
              IsOkAndHoldsRows({{2, "app"}, {3, "app"}}));
}

// Building a table resolves the functions its columns call, but not the tables
// those functions read.
TEST_F(TableLookupsTest, TableDefaultsCanReadEachOtherThroughFunctions) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE TABLE A (Id INT64) PRIMARY KEY (Id)",
                    "CREATE TABLE app.B (Id INT64) PRIMARY KEY (Id)",
                    "CREATE FUNCTION CountA() RETURNS INT64 AS "
                    "((SELECT COUNT(*) FROM A))",
                    "CREATE FUNCTION CountB() RETURNS INT64 AS "
                    "((SELECT COUNT(*) FROM app.B))",
                    "ALTER TABLE A ADD COLUMN InB INT64 DEFAULT (CountB())",
                    "ALTER TABLE A ADD COLUMN InA INT64 DEFAULT (CountA())",
                    "ALTER TABLE app.B ADD COLUMN InA INT64 "
                    "DEFAULT (CountA())"})
          .status());
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO app.B (Id) VALUES (1)"}).status());
  GOOGLESQL_ASSERT_OK(CommitDml({"INSERT INTO A (Id) VALUES (1)"}).status());
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO app.B (Id) VALUES (2)"}).status());
  EXPECT_THAT(Query("SELECT Id, InB, InA FROM A"),
              IsOkAndHoldsRows({{1, 1, 0}}));
  EXPECT_THAT(Query("SELECT Id, InA FROM app.B ORDER BY Id"),
              IsOkAndHoldsRows({{1, 0}, {2, 1}}));
}

TEST_F(TableLookupsTest, StatementsCanRunInParallel) {
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([this, i] {
      for (int j = 0; j < 20; ++j) {
        if (i % 2 == 0) {
          EXPECT_THAT(Query("SELECT a.Upper, b.Kind FROM Items a "
                            "CROSS JOIN app.Items b"),
                      IsOkAndHoldsRows({{"UNNAMED", "app"}}));
        } else {
          EXPECT_THAT(Query("SELECT Upper FROM app.ItemNames"),
                      IsOkAndHoldsRows({{"UNNAMED"}}));
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
