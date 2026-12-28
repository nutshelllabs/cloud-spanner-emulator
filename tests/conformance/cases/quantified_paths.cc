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
#include <tuple>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "absl/flags/declare.h"
#include "absl/flags/flag.h"
#include "absl/flags/reflection.h"
#include "absl/status/status.h"
#include "google/cloud/options.h"
#include "google/cloud/spanner/client.h"
#include "google/cloud/spanner/options.h"
#include "google/cloud/spanner/retry_policy.h"
#include "tests/conformance/common/database_test_base.h"
#include "googlesql/base/status_macros.h"

ABSL_DECLARE_FLAG(int64_t, max_intermediate_byte_size);

namespace google {
namespace spanner {
namespace emulator {
namespace test {

namespace {

constexpr int64_t kLayers = 6;
constexpr int64_t kLayerSize = 4;
constexpr int kNameBytes = 100000;

int64_t NodeId(int64_t layer, int64_t index) {
  return layer == 0 ? 0 : (layer - 1) * kLayerSize + index + 1;
}

// One node links to all nodes of the first layer, and each node of a layer to
// all nodes of the next one, so 4^6 paths lead to the last layer.
class QuantifiedPathsTest : public DatabaseTest {
 public:
  absl::Status SetUpDatabase() override {
    GOOGLESQL_RETURN_IF_ERROR(SetSchema({
        "CREATE TABLE Node (Id INT64 NOT NULL, Name STRING(MAX)) "
        "PRIMARY KEY (Id)",
        "CREATE TABLE Link (Src INT64 NOT NULL, Dst INT64 NOT NULL) "
        "PRIMARY KEY (Src, Dst)",
        "CREATE PROPERTY GRAPH Layers NODE TABLES (Node KEY (Id)) "
        "EDGE TABLES (Link KEY (Src, Dst) "
        "SOURCE KEY (Src) REFERENCES Node (Id) "
        "DESTINATION KEY (Dst) REFERENCES Node (Id))",
    }));
    const std::string name(kNameBytes, 'n');
    std::vector<ValueRow> nodes = {{NodeId(0, 0), name}};
    std::vector<ValueRow> links;
    for (int64_t layer = 1; layer <= kLayers; ++layer) {
      for (int64_t to = 0; to < kLayerSize; ++to) {
        nodes.push_back({NodeId(layer, to), name});
        for (int64_t from = 0; from < (layer == 1 ? 1 : kLayerSize); ++from) {
          links.push_back({NodeId(layer - 1, from), NodeId(layer, to)});
        }
      }
    }
    GOOGLESQL_RETURN_IF_ERROR(
        MultiInsert("Node", {"Id", "Name"}, nodes).status());
    return MultiInsert("Link", {"Src", "Dst"}, links).status();
  }
};

// Queued paths share their nodes. Counted at full size for each path, these
// would exceed the query memory limit although they take a few megabytes.
TEST_F(QuantifiedPathsTest, ManyPathsOverLargeNodesFitInMemory) {
  // The client would retry a query that ran out of memory for ten minutes.
  auto rows = client().ExecuteQuery(
      SqlStatement(
          "SELECT COUNT(*) FROM GRAPH_TABLE(Layers MATCH ANY SHORTEST "
          "(a:Node {Id: 0})(-[:Link]->(b:Node)){6, 6} RETURN 1 AS found)"),
      cloud::Options{}.set<cloud::spanner::SpannerRetryPolicyOption>(
          cloud::spanner::LimitedErrorCountRetryPolicy(0).clone()));
  auto row = cloud::spanner::GetSingularRow(
      cloud::spanner::StreamOf<std::tuple<std::int64_t>>(rows));
  ASSERT_TRUE(row.ok()) << row.status();
  EXPECT_EQ(std::get<0>(*row), 4);
}

// The paths themselves still count. All nodes link to each other here, so the
// search reaches 8^6 paths. The query keeps one of them for each pair of nodes.
TEST_F(QuantifiedPathsTest, ASearchWithTooManyPathsRunsOutOfMemory) {
  GOOGLESQL_ASSERT_OK(UpdateSchema(
      {"CREATE TABLE Dot (Id INT64 NOT NULL) PRIMARY KEY (Id)",
       "CREATE TABLE Line (Src INT64 NOT NULL, Dst INT64 NOT NULL) "
       "PRIMARY KEY (Src, Dst)",
       "CREATE PROPERTY GRAPH Mesh NODE TABLES (Dot KEY (Id)) "
       "EDGE TABLES (Line KEY (Src, Dst) "
       "SOURCE KEY (Src) REFERENCES Dot (Id) "
       "DESTINATION KEY (Dst) REFERENCES Dot (Id))"}));
  GOOGLESQL_ASSERT_OK(CommitDml(
      {SqlStatement("INSERT INTO Dot (Id) SELECT i FROM "
                    "UNNEST(GENERATE_ARRAY(1, 8)) i"),
       SqlStatement("INSERT INTO Line (Src, Dst) SELECT i, j FROM "
                    "UNNEST(GENERATE_ARRAY(1, 8)) i, "
                    "UNNEST(GENERATE_ARRAY(1, 8)) j")}));
  absl::FlagSaver flag_saver;
  absl::SetFlag(&FLAGS_max_intermediate_byte_size, 16 << 20);
  auto rows = client().ExecuteQuery(
      SqlStatement("SELECT COUNT(*) FROM GRAPH_TABLE(Mesh MATCH ANY "
                   "(a:Dot)-[:Line]->{5}(b:Dot) RETURN 1 AS found)"),
      cloud::Options{}.set<cloud::spanner::SpannerRetryPolicyOption>(
          cloud::spanner::LimitedErrorCountRetryPolicy(0).clone()));
  auto row = cloud::spanner::GetSingularRow(
      cloud::spanner::StreamOf<std::tuple<std::int64_t>>(rows));
  EXPECT_EQ(row.status().code(), cloud::StatusCode::kResourceExhausted)
      << row.status();
}

TEST_F(QuantifiedPathsTest, APathOfZeroHopsKeepsTheNodesProperties) {
  GOOGLESQL_ASSERT_OK(UpdateSchema(
      {"CREATE TABLE Person (Id INT64 NOT NULL, Name STRING(MAX)) "
       "PRIMARY KEY (Id)",
       "CREATE TABLE Account (Id INT64 NOT NULL, Balance INT64) "
       "PRIMARY KEY (Id)",
       "CREATE TABLE Owns (Id INT64 NOT NULL, AccountId INT64 NOT NULL) "
       "PRIMARY KEY (Id, AccountId)",
       "CREATE PROPERTY GRAPH Bank NODE TABLES (Person, Account) "
       "EDGE TABLES (Owns SOURCE KEY (Id) REFERENCES Person (Id) "
       "DESTINATION KEY (AccountId) REFERENCES Account (Id) NO PROPERTIES)"}));
  GOOGLESQL_ASSERT_OK(Insert("Account", {"Id", "Balance"}, {1, 100}));
  EXPECT_THAT(
      Query("GRAPH Bank MATCH p = ((x:Person)-[:Owns]->(y:Account)){0, 1}"
            "(b:Account) RETURN b.Balance AS b, PATH_LAST(p).Balance AS p"),
      IsOkAndHoldsRows({{100, 100}}));
}

}  // namespace

}  // namespace test
}  // namespace emulator
}  // namespace spanner
}  // namespace google
