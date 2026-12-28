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

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/flags/flag.h"
#include "absl/flags/reflection.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/substitute.h"
#include "common/config.h"
#include "tests/conformance/common/database_test_base.h"

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace {

// Runs generated queries with and without filters narrowing the scans, and
// expects the same rows.
class FilterPushdownTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    return SetSchema({
        R"(CREATE TABLE Items (
             Scope STRING(36),
             Id INT64,
             Day TIMESTAMP,
             Kind STRING(MAX),
             Amount INT64,
           ) PRIMARY KEY (Scope, Id DESC, Day))",
        "CREATE INDEX ItemsByKind ON Items(Kind, Amount DESC)",
        "CREATE NULL_FILTERED INDEX ItemsByAmount ON Items(Amount, Kind)",
        R"(CREATE TABLE Nodes (
             Id INT64 NOT NULL,
             Version INT64 NOT NULL,
             Scope STRING(36),
             Kind STRING(MAX),
           ) PRIMARY KEY (Id, Version DESC))",
        "CREATE INDEX NodesByScope ON Nodes(Scope, Kind, Id)",
        R"(CREATE TABLE Edges (
             FromId INT64 NOT NULL,
             FromVersion INT64 NOT NULL,
             ToId INT64 NOT NULL,
             ToVersion INT64 NOT NULL,
             Strong BOOL,
           ) PRIMARY KEY (FromId, FromVersion DESC, ToId, ToVersion DESC))",
        "CREATE INDEX EdgesByTo ON Edges(ToId, ToVersion DESC)",
        R"(CREATE PROPERTY GRAPH NodeGraph
             NODE TABLES (Nodes KEY (Id, Version) LABEL Node
               PROPERTIES (Id, Version, Scope, Kind))
             EDGE TABLES (Edges KEY (FromId, FromVersion, ToId, ToVersion)
               SOURCE KEY (FromId, FromVersion) REFERENCES Nodes (Id, Version)
               DESTINATION KEY (ToId, ToVersion) REFERENCES Nodes (Id, Version)
               LABEL Edge PROPERTIES (Strong, FromId, ToId)))",
    });
  }

 protected:
  static constexpr int kWriteRounds = 5;
  static constexpr int kQueries = 150;

  int Pick(int count) {
    return std::uniform_int_distribution<int>(0, count - 1)(random_);
  }

  std::string Pick(const std::vector<std::string>& choices) {
    return choices[Pick(static_cast<int>(choices.size()))];
  }

  std::string StringLiteral(const std::string& prefix) {
    return Pick(8) == 0 ? "CAST(NULL AS STRING)"
                        : absl::StrCat("'", prefix, Pick(4), "'");
  }

  std::string Int64Literal() {
    return Pick(8) == 0 ? "CAST(NULL AS INT64)" : absl::StrCat(Pick(9));
  }

  std::string TimestampLiteral() {
    return Pick(8) == 0
               ? "CAST(NULL AS TIMESTAMP)"
               : absl::StrCat("TIMESTAMP '2026-01-0", 1 + Pick(4), "'");
  }

  std::string Literal(const std::string& column) {
    if (column == "Scope") return StringLiteral("s");
    if (column == "Kind") return StringLiteral("k");
    if (column == "Day") return TimestampLiteral();
    return Int64Literal();
  }

  std::string Predicate(const std::string& table, const std::string& column) {
    const std::string name = absl::StrCat(table, ".", column);
    switch (Pick(9)) {
      case 0:
      case 1:
      case 2:
        return absl::StrCat(name, " = ", Literal(column));
      case 3:
        return absl::StrCat(name, " IN (", Literal(column), ", ",
                            Literal(column), ", ", Literal(column), ")");
      case 4:
        return absl::StrCat(name, Pick({" < ", " <= ", " > ", " >= "}),
                            Literal(column));
      case 5:
        return absl::StrCat(Literal(column), Pick({" < ", " <= ", " > "}),
                            name);
      case 6:
        return absl::StrCat(name, " BETWEEN ", Literal(column), " AND ",
                            Literal(column));
      case 7:
        return absl::StrCat(name, Pick({" IS NULL", " IS NOT NULL"}));
      default:
        return absl::StrCat("(", name, " = ", Literal(column), " OR ", name,
                            " IS NULL)");
    }
  }

  std::string Predicates(const std::string& table,
                         const std::vector<std::string>& columns) {
    std::vector<std::string> predicates;
    const int count = 1 + Pick(3);
    for (int i = 0; i < count; ++i) {
      predicates.push_back(Predicate(table, Pick(columns)));
    }
    return absl::StrJoin(predicates, " AND ");
  }

  std::string RandomQuery() {
    const std::vector<std::string> item_columns = {"Scope", "Scope", "Id",
                                                   "Day",   "Kind",  "Amount"};
    const std::vector<std::string> node_columns = {"Id", "Version", "Scope",
                                                   "Kind"};
    switch (Pick(8)) {
      case 0:
      case 1:
        return absl::StrCat("SELECT * FROM Items i WHERE ",
                            Predicates("i", item_columns));
      case 2:
        return absl::StrCat(
            "SELECT i.Kind, COUNT(*), SUM(i.Amount) FROM Items i WHERE ",
            Predicates("i", item_columns), " GROUP BY i.Kind");
      case 3:
        return absl::StrCat(
            "SELECT a.Scope, a.Id, a.Day, b.Id, b.Day FROM Items a ",
            Pick({"JOIN", "LEFT JOIN", "FULL JOIN"}),
            " Items b ON a.Scope = b.Scope AND a.Amount = b.Amount AND ",
            Predicates("b", item_columns), " WHERE ",
            Predicates("a", item_columns));
      case 4:
        return absl::StrCat(
            "SELECT n.Id, n.Version, ARRAY(SELECT e.ToId FROM Edges e WHERE "
            "e.FromId = n.Id AND e.FromVersion = n.Version ORDER BY e.ToId) "
            "FROM Nodes n WHERE ",
            Predicates("n", node_columns));
      case 5:
        return absl::StrCat(
            "SELECT * FROM GRAPH_TABLE(NodeGraph MATCH (n:Node WHERE ",
            Predicates("n", node_columns),
            ") RETURN n.Id, n.Version, n.Scope, n.Kind)");
      case 6:
        return absl::Substitute(
            "SELECT * FROM GRAPH_TABLE(NodeGraph MATCH (a:Node {Scope: $0})"
            "-[e:Edge]->(b:Node WHERE $1) RETURN a.Id AS aid, a.Version AS av, "
            "e.Strong, b.Id AS bid, b.Version AS bv)",
            StringLiteral("s"), Predicates("b", node_columns));
      default:
        return absl::Substitute(
            "SELECT * FROM GRAPH_TABLE(NodeGraph MATCH (a:Node) MATCH "
            "(a)<-[e:Edge]-(b:Node {Kind: $0}) WHERE $1 RETURN a.Id AS aid, "
            "a.Version AS av, b.Id AS bid, b.Version AS bv)",
            StringLiteral("k"), Predicates("a", node_columns));
    }
  }

  std::vector<std::string> RandomWrites() {
    std::vector<std::string> statements;
    for (int i = 0; i < 25; ++i) {
      statements.push_back(absl::Substitute(
          "INSERT OR UPDATE INTO Items (Scope, Id, Day, Kind, Amount) "
          "VALUES ($0, $1, $2, $3, $4)",
          StringLiteral("s"), Int64Literal(), TimestampLiteral(),
          StringLiteral("k"), Int64Literal()));
    }
    for (int i = 0; i < 12; ++i) {
      statements.push_back(absl::Substitute(
          "INSERT OR UPDATE INTO Nodes (Id, Version, Scope, Kind) "
          "VALUES ($0, $1, $2, $3)",
          Pick(9), Pick(3), StringLiteral("s"), StringLiteral("k")));
      statements.push_back(absl::Substitute(
          "INSERT OR UPDATE INTO Edges "
          "(FromId, FromVersion, ToId, ToVersion, Strong) "
          "VALUES ($0, $1, $2, $3, $4)",
          Pick(9), Pick(3), Pick(9), Pick(3), Pick({"TRUE", "FALSE", "NULL"})));
    }
    statements.push_back(absl::StrCat("DELETE FROM Items i WHERE ",
                                      Predicate("i", "Id"), " AND ",
                                      Predicate("i", "Scope")));
    statements.push_back(
        absl::StrCat("UPDATE Items i SET Amount = 7, Kind = 'k1' WHERE ",
                     Predicate("i", "Scope")));
    statements.push_back(absl::StrCat("DELETE FROM Nodes n WHERE n.Id = ",
                                      Pick(9), " AND n.Version = ", Pick(3)));
    return statements;
  }

  static std::vector<std::string> Printed(const std::vector<ValueRow>& rows) {
    std::vector<std::string> printed;
    printed.reserve(rows.size());
    for (const ValueRow& row : rows) {
      std::ostringstream out;
      for (const auto& value : row.values()) {
        out << value << "|";
      }
      printed.push_back(out.str());
    }
    std::sort(printed.begin(), printed.end());
    return printed;
  }

  // The number of rows 'run' returns, after checking they do not depend on
  // filter pushdown.
  template <typename Run>
  int ExpectSameRows(const std::string& query, Run run) {
    SCOPED_TRACE(query);
    absl::SetFlag(&FLAGS_disable_query_key_filter_pushdown, true);
    absl::StatusOr<std::vector<ValueRow>> whole = run(query);
    absl::SetFlag(&FLAGS_disable_query_key_filter_pushdown, false);
    absl::StatusOr<std::vector<ValueRow>> narrowed = run(query);
    GOOGLESQL_EXPECT_OK(whole);
    GOOGLESQL_EXPECT_OK(narrowed);
    if (!whole.ok() || !narrowed.ok()) {
      return 0;
    }
    EXPECT_EQ(Printed(*narrowed), Printed(*whole));
    return static_cast<int>(whole->size());
  }

  absl::FlagSaver flag_saver_;
  std::mt19937 random_{20261222};
};

TEST_F(FilterPushdownTest, GeneratedQueriesReturnTheSameRows) {
  std::vector<Timestamp> written_at;
  for (int round = 0; round < kWriteRounds; ++round) {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(auto commit, CommitDml(RandomWrites()));
    written_at.push_back(commit.commit_timestamp);
  }

  int rows = 0;
  int stale_rows = 0;
  for (int i = 0; i < kQueries; ++i) {
    rows += ExpectSameRows(RandomQuery(),
                           [this](const std::string& q) { return Query(q); });
    const Timestamp at = written_at[Pick(kWriteRounds)];
    stale_rows += ExpectSameRows(RandomQuery(), [&](const std::string& q) {
      return QuerySingleUseTransaction(
          Transaction::SingleUseOptions(Transaction::ReadOnlyOptions(at)),
          SqlStatement(q));
    });
  }
  EXPECT_GT(rows, kQueries / 3);
  EXPECT_GT(stale_rows, kQueries / 3);
}

TEST_F(FilterPushdownTest, UncommittedWritesAreReadTheSame) {
  GOOGLESQL_ASSERT_OK(CommitDml(RandomWrites()));
  Transaction txn{Transaction::ReadWriteOptions()};
  int rows = 0;
  for (int round = 0; round < 3; ++round) {
    for (const std::string& statement : RandomWrites()) {
      GOOGLESQL_ASSERT_OK(ExecuteDmlTransaction(txn, SqlStatement(statement)));
    }
    for (int i = 0; i < kQueries / 3; ++i) {
      rows += ExpectSameRows(RandomQuery(), [&](const std::string& q) {
        return QueryTransaction(txn, q);
      });
    }
  }
  EXPECT_GT(rows, kQueries / 3);
  GOOGLESQL_EXPECT_OK(Rollback(txn));
}

TEST_F(FilterPushdownTest, InsertsHaveTheSameOutcome) {
  for (int round = 0; round < kWriteRounds; ++round) {
    GOOGLESQL_ASSERT_OK(CommitDml(RandomWrites()).status());
  }
  int refused = 0;
  int accepted = 0;
  for (int i = 0; i < kQueries; ++i) {
    std::vector<std::string> rows;
    const int row_count = 1 + Pick(3);
    for (int row = 0; row < row_count; ++row) {
      rows.push_back(absl::Substitute("($0, $1, $2, $3, $4)",
                                      StringLiteral("s"), Int64Literal(),
                                      TimestampLiteral(), StringLiteral("k"),
                                      Int64Literal()));
    }
    const std::string insert = absl::StrCat(
        Pick({"INSERT", "INSERT OR IGNORE", "INSERT OR UPDATE"}),
        " INTO Items (Scope, Id, Day, Kind, Amount) VALUES ",
        absl::StrJoin(rows, ", "));
    SCOPED_TRACE(insert);
    std::vector<std::string> outcomes;
    for (const bool disabled : {true, false}) {
      absl::SetFlag(&FLAGS_disable_query_key_filter_pushdown, disabled);
      Transaction txn{Transaction::ReadWriteOptions()};
      auto result = ExecuteDmlTransaction(txn, SqlStatement(insert));
      if (result.ok()) {
        GOOGLESQL_ASSERT_OK_AND_ASSIGN(
            auto items, QueryTransaction(txn, "SELECT * FROM Items"));
        outcomes.push_back(absl::StrCat(result->RowsModified(), "\n",
                                        absl::StrJoin(Printed(items), "\n")));
      } else {
        outcomes.push_back(result.status().ToString());
      }
      GOOGLESQL_ASSERT_OK(Rollback(txn));
      ++(result.ok() ? accepted : refused);
    }
    EXPECT_EQ(outcomes[1], outcomes[0]);
  }
  EXPECT_GT(refused, 0);
  EXPECT_GT(accepted, 0);
}

TEST_F(FilterPushdownTest, ParametersReturnTheSameRows) {
  for (int round = 0; round < kWriteRounds; ++round) {
    GOOGLESQL_ASSERT_OK(CommitDml(RandomWrites()).status());
  }
  const SqlStatement::ParamType params = {
      {"scope", Value("s1")},
      {"kind", Value("k1")},
      {"no_kind", Null<std::string>()},
      {"low", Value(2)},
      {"high", Value(6)},
      {"ids", Value(std::vector<std::int64_t>{1, 3, 5})}};
  int rows = 0;
  for (const char* query : {
           "SELECT * FROM Items i WHERE i.Scope = @scope AND i.Id >= @low",
           "SELECT * FROM Items i WHERE i.Scope = @scope AND i.Id >= @low AND "
           "i.Id < @high AND i.Kind = @kind",
           "SELECT * FROM Items i WHERE i.Kind = @no_kind",
           "SELECT * FROM Nodes n WHERE n.Id IN UNNEST(@ids)",
           "SELECT * FROM GRAPH_TABLE(NodeGraph MATCH (n:Node {Scope: @scope, "
           "Kind: @kind}) RETURN n.Id, n.Version)",
           "SELECT * FROM GRAPH_TABLE(NodeGraph MATCH (n:Node WHERE n.Id IN "
           "UNNEST(@ids) AND n.Id < @high)-[e:Edge]->(m:Node) "
           "RETURN n.Id AS nid, n.Version AS nv, m.Id AS mid, m.Version AS mv)",
       }) {
    rows += ExpectSameRows(query, [&](const std::string& q) {
      return QueryWithParams(q, params);
    });
  }
  EXPECT_GT(rows, 0);
}

TEST_F(FilterPushdownTest, RowsAreFoundAfterAKeyColumnChangesType) {
  GOOGLESQL_ASSERT_OK(UpdateSchema({"CREATE TABLE Retyped (K STRING(10) NOT "
                                    "NULL, V INT64) PRIMARY KEY (K)"})
                          .status());
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO Retyped (K, V) VALUES ('a', 1)"}).status());
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER TABLE Retyped ALTER COLUMN K BYTES(MAX) NOT NULL"})
          .status());

  for (const char* where :
       {"K = b'a'", "K >= b'a'", "K IN UNNEST([b'a', b'b'])"}) {
    EXPECT_EQ(ExpectSameRows(absl::StrCat("SELECT V FROM Retyped WHERE ", where),
                             [this](const std::string& q) { return Query(q); }),
              1);
  }
}

TEST_F(FilterPushdownTest, AnIndexOnARetypedColumnIsNotUsed) {
  GOOGLESQL_ASSERT_OK(UpdateSchema(
      {"CREATE TABLE Retyped (Id INT64 NOT NULL, Kind STRING(10), "
       "S STRING(10)) PRIMARY KEY (Id)",
       "CREATE INDEX RetypedByKind ON Retyped(Kind, S)"}));
  GOOGLESQL_ASSERT_OK(CommitDml({"INSERT INTO Retyped (Id, Kind, S) "
                                 "VALUES (1, 'k', 'x'), (2, 'k', 'y')"}));
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER TABLE Retyped ALTER COLUMN S BYTES(10)"}));
  GOOGLESQL_ASSERT_OK(CommitDml(
      {"INSERT INTO Retyped (Id, Kind, S) VALUES (3, 'k', b'z')"}));

  EXPECT_EQ(ExpectSameRows("SELECT Id FROM Retyped WHERE Kind = 'k'",
                           [this](const std::string& q) { return Query(q); }),
            3);
}

TEST_F(FilterPushdownTest, InsertOrIgnoreReturnsTheInsertedRows) {
  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"CREATE TABLE Notes (Id INT64 NOT NULL, S STRING(MAX)) "
                    "PRIMARY KEY (Id)"}));
  GOOGLESQL_ASSERT_OK(CommitDml({"INSERT INTO Notes (Id, S) VALUES (2, 'old')"}));
  std::vector<ValueRow> returned;
  GOOGLESQL_ASSERT_OK(CommitDmlReturning(
      {SqlStatement("INSERT OR IGNORE INTO Notes (Id, S) VALUES (1, 'new'), "
                    "(2, 'x'), (3, 'a'), (3, 'b') THEN RETURN Id, S")},
      returned));
  EXPECT_THAT(absl::StatusOr<std::vector<ValueRow>>(returned),
              IsOkAndHoldsUnorderedRows({{1, "new"}, {3, "a"}}));
}

TEST_F(FilterPushdownTest, AnIndexThatLostItsNullFilterIsNotUsed) {
  GOOGLESQL_ASSERT_OK(UpdateSchema(
      {"CREATE TABLE Sparse (Id INT64 NOT NULL, X INT64, Y INT64) "
       "PRIMARY KEY (Id)",
       "CREATE INDEX SparseByX ON Sparse(X) STORING (Y) WHERE Y IS NOT NULL"}));
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO Sparse (Id, X, Y) VALUES (1, 7, NULL)"}));
  const std::string query = "SELECT Id FROM Sparse WHERE X = 7";
  auto run = [this](const std::string& q) { return Query(q); };
  EXPECT_EQ(ExpectSameRows(query, run), 1);

  GOOGLESQL_ASSERT_OK(
      UpdateSchema({"ALTER INDEX SparseByX DROP STORED COLUMN Y"}));
  EXPECT_EQ(ExpectSameRows(query, run), 1);
}

TEST_F(FilterPushdownTest, AnotherTransactionsIndexReadDoesNotAbortAQuery) {
  config::set_abort_current_transaction_probability(0);
  GOOGLESQL_ASSERT_OK(
      CommitDml({"INSERT INTO Nodes (Id, Version, Scope, Kind) "
                 "VALUES (1, 1, 's1', 'k1')"}));
  Transaction index_reader{Transaction::ReadWriteOptions()};
  GOOGLESQL_ASSERT_OK(
      ReadAllWithIndex(index_reader, "Nodes", "NodesByScope", {"Id"}));

  Transaction querying{Transaction::ReadWriteOptions()};
  EXPECT_EQ(ExpectSameRows("SELECT Id FROM Nodes WHERE Scope = 's1'",
                           [&](const std::string& q) {
                             return QueryTransaction(querying, q);
                           }),
            1);
  GOOGLESQL_EXPECT_OK(Rollback(querying));
  GOOGLESQL_EXPECT_OK(Rollback(index_reader));
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
