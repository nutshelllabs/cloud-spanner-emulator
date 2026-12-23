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

#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/status/status.h"
#include "tests/conformance/common/database_test_base.h"
#include "googlesql/base/status_macros.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace {

using ::googlesql_base::testing::StatusIs;
using ::testing::HasSubstr;

constexpr char kNamesGraph[] =
    "CREATE PROPERTY GRAPH People NODE TABLES (Person KEY (Id) "
    "LABEL Person PROPERTIES (Id, Name))";
constexpr char kNicknamesGraph[] =
    "CREATE PROPERTY GRAPH People NODE TABLES (Person KEY (Id) "
    "LABEL Person PROPERTIES (Id, Nickname AS Name))";
constexpr char kGraphQuery[] =
    "SELECT * FROM GRAPH_TABLE(People MATCH (p:Person) RETURN p.Id, p.Name)";

class PropertyGraphSchemaChangesTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    GOOGLESQL_RETURN_IF_ERROR(SetSchema({
        "CREATE TABLE Person (Id INT64 NOT NULL, Name STRING(MAX), "
        "Nickname STRING(MAX)) PRIMARY KEY (Id)",
        kNamesGraph,
    }));
    return CommitDml({"INSERT INTO Person (Id, Name, Nickname) "
                      "VALUES (1, 'Margaret', 'Peggy')"})
        .status();
  }
};

TEST_F(PropertyGraphSchemaChangesTest, ARecreatedGraphReplacesTheOldOne) {
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Margaret"}}));

  GOOGLESQL_ASSERT_OK(UpdateSchema({"DROP PROPERTY GRAPH People"}).status());
  EXPECT_THAT(Query("SELECT Name FROM Person WHERE Id = 1"),
              IsOkAndHoldsRows({{"Margaret"}}));
  EXPECT_FALSE(Query(kGraphQuery).ok());

  GOOGLESQL_ASSERT_OK(UpdateSchema({kNicknamesGraph}).status());
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Peggy"}}));

  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP PROPERTY GRAPH People", kNamesGraph}).status());
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Margaret"}}));
}

TEST_F(PropertyGraphSchemaChangesTest, AnOldTimestampReadsTheOldGraph) {
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto commit,
      CommitDml({"UPDATE Person SET Nickname = 'Meg' WHERE Id = 1"}));
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP PROPERTY GRAPH People", kNicknamesGraph}).status());
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Meg"}}));
  EXPECT_THAT(
      QuerySingleUseTransaction(
          Transaction::SingleUseOptions(
              Transaction::ReadOnlyOptions(commit.commit_timestamp)),
          SqlStatement(kGraphQuery)),
      IsOkAndHoldsRows({{1, "Margaret"}}));
}

TEST_F(PropertyGraphSchemaChangesTest, OneQueryCanUseAGraphTwice) {
  EXPECT_THAT(Query("SELECT a.Name, b.Name FROM GRAPH_TABLE(People "
                    "MATCH (p:Person) RETURN p.Id, p.Name) a JOIN "
                    "GRAPH_TABLE(people MATCH (p:Person) RETURN p.Id, p.Name) "
                    "b ON a.Id = b.Id"),
              IsOkAndHoldsRows({{"Margaret", "Margaret"}}));
}

TEST_F(PropertyGraphSchemaChangesTest, AViewReadsTheRecreatedGraph) {
  constexpr char kViewQuery[] = "SELECT Id, Name FROM PeopleView";
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE VIEW PeopleView SQL SECURITY INVOKER AS "
                    "GRAPH People MATCH (p:Person) "
                    "RETURN p.Id AS Id, p.Name AS Name"})
          .status());
  EXPECT_THAT(Query(kViewQuery), IsOkAndHoldsRows({{1, "Margaret"}}));

  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP PROPERTY GRAPH People", kNicknamesGraph}).status());
  EXPECT_THAT(Query(kViewQuery), IsOkAndHoldsRows({{1, "Peggy"}}));

  GOOGLESQL_ASSERT_OK(UpdateSchema({"DROP PROPERTY GRAPH People"}).status());
  EXPECT_THAT(Query(kViewQuery),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Property graph not found: People")));

  GOOGLESQL_ASSERT_OK(UpdateSchema({kNamesGraph}).status());
  EXPECT_THAT(Query(kViewQuery), IsOkAndHoldsRows({{1, "Margaret"}}));
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
