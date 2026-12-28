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
#include <utility>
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

TEST_F(PropertyGraphSchemaChangesTest, ADroppedIndexLeavesTheGraphAlone) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE INDEX PersonByLowerName ON Person(LOWER(Name))",
                    "CREATE OR REPLACE PROPERTY GRAPH People NODE TABLES "
                    "(Person KEY (Id) LABEL Person PROPERTIES ALL COLUMNS)"})
          .status());
  GOOGLESQL_ASSERT_OK(UpdateSchema({"DROP INDEX PersonByLowerName"}).status());
  EXPECT_THAT(Query("SELECT 1"), IsOkAndHoldsRows({{1}}));
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Margaret"}}));
}

TEST_F(PropertyGraphSchemaChangesTest, ChangesThatBreakAGraphAreRefused) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE VIEW Names SQL SECURITY INVOKER AS "
                    "SELECT p.Id, p.Name FROM Person p",
                    "CREATE PROPERTY GRAPH NameGraph NODE TABLES "
                    "(Names KEY (Id) LABEL Name PROPERTIES (Id, Name))",
                    "CREATE TABLE Pet (Id INT64, Kind STRING(MAX)) "
                    "PRIMARY KEY (Id)",
                    "CREATE PROPERTY GRAPH Pets NODE TABLES (Pet KEY (Id))"})
          .status());
  const std::vector<std::pair<std::string, std::string>> changes = {
      {"DROP TABLE Pet",
       "Cannot drop table Pet because it is used by the property graph(s) "
       "Pets"},
      {"ALTER TABLE Pet DROP COLUMN Kind",
       "Cannot drop column Kind from the table Pet because it is used by the "
       "property graph(s) Pets"},
      {"ALTER TABLE Pet ALTER COLUMN Kind BYTES(MAX)",
       "Cannot change the type of column Kind of the table Pet because it is "
       "used by the property graph(s) Pets"},
      {"ALTER TABLE Pet RENAME TO Animal", "property graph(s) Pets"},
      {"DROP VIEW Names",
       "Cannot drop view Names because it is used by the property graph(s) "
       "NameGraph"},
      {"CREATE OR REPLACE VIEW Names SQL SECURITY INVOKER AS "
       "SELECT p.Id FROM Person p",
       "property graph(s) NameGraph"},
  };
  for (const auto& [change, message] : changes) {
    EXPECT_THAT(UpdateSchema({change}),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         HasSubstr(message)))
        << change;
    EXPECT_THAT(Query("SELECT 1"), IsOkAndHoldsRows({{1}})) << change;
  }
  EXPECT_THAT(Query("SELECT * FROM GRAPH_TABLE(NameGraph MATCH (n) "
                    "RETURN n.Id, n.Name)"),
              IsOkAndHoldsRows({{1, "Margaret"}}));

  // Fixing the graph later in the same request comes too late.
  EXPECT_THAT(UpdateSchema({"ALTER TABLE Pet DROP COLUMN Kind",
                            "DROP PROPERTY GRAPH Pets"}),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(PropertyGraphSchemaChangesTest, AGraphCannotBeInANamedSchema) {
  EXPECT_THAT(UpdateSchema({"CREATE SCHEMA app",
                            "CREATE PROPERTY GRAPH `app.People` "
                            "NODE TABLES (Person KEY (Id))"}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(Query("SELECT 1"), IsOkAndHoldsRows({{1}}));
}

TEST_F(PropertyGraphSchemaChangesTest, AGraphUsesTablesOfANamedSchema) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE SCHEMA app",
                    "CREATE TABLE app.Pet (Id INT64, Kind STRING(MAX), "
                    "Age INT64) PRIMARY KEY (Id)",
                    "CREATE PROPERTY GRAPH Pets NODE TABLES (app.Pet AS Pet "
                    "KEY (Id) LABEL Pet PROPERTIES (Id, Kind))"})
          .status());
  EXPECT_THAT(UpdateSchema({"ALTER TABLE app.Pet DROP COLUMN Kind"}),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("property graph(s) Pets")));
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER TABLE app.Pet DROP COLUMN Age"}).status());
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO app.Pet (Id, Kind) VALUES (1, 'cat')"}).status());
  EXPECT_THAT(Query("SELECT * FROM GRAPH_TABLE(Pets MATCH (p:Pet) "
                    "RETURN p.Id, p.Kind)"),
              IsOkAndHoldsRows({{1, "cat"}}));
}

TEST_F(PropertyGraphSchemaChangesTest, ChangesTheGraphDoesNotNoticeWork) {
  // No graph uses the column.
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER TABLE Person DROP COLUMN Nickname",
                    "ALTER TABLE Person ALTER COLUMN Name STRING(100)"})
          .status());
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({{1, "Margaret"}}));

  // The graph lets go of the column first.
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER TABLE Person ADD COLUMN Title STRING(MAX)",
                    "CREATE OR REPLACE PROPERTY GRAPH People NODE TABLES "
                    "(Person KEY (Id) LABEL Person PROPERTIES (Id))",
                    "ALTER TABLE Person DROP COLUMN Name"})
          .status());
  EXPECT_THAT(
      Query("SELECT * FROM GRAPH_TABLE(People MATCH (p:Person) RETURN p.Id)"),
      IsOkAndHoldsRows({{1}}));

  // The graph goes away and comes back.
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"DROP PROPERTY GRAPH People", "DROP TABLE Person",
                    "CREATE TABLE Person (Id INT64, Name STRING(MAX)) "
                    "PRIMARY KEY (Id)",
                    kNamesGraph})
          .status());
  EXPECT_THAT(Query(kGraphQuery), IsOkAndHoldsRows({}));
}

TEST_F(PropertyGraphSchemaChangesTest, AViewCanBeReplacedBeforeItsGraph) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE VIEW Names SQL SECURITY INVOKER AS "
                    "SELECT p.Id, p.Name FROM Person p",
                    "CREATE PROPERTY GRAPH NameGraph NODE TABLES "
                    "(Names KEY (Id) LABEL Name PROPERTIES (Id, Name))"})
          .status());
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE OR REPLACE VIEW Names SQL SECURITY INVOKER AS "
                    "SELECT p.Id, p.Name, p.Nickname FROM Person p",
                    "CREATE OR REPLACE PROPERTY GRAPH NameGraph NODE TABLES "
                    "(Names KEY (Id) LABEL Name "
                    "PROPERTIES (Id, Name, Nickname))"})
          .status());
  EXPECT_THAT(Query("SELECT * FROM GRAPH_TABLE(NameGraph MATCH (n) "
                    "RETURN n.Name, n.Nickname)"),
              IsOkAndHoldsRows({{"Margaret", "Peggy"}}));
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
