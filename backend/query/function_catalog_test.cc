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

#include "backend/query/function_catalog.h"

#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "googlesql/public/function.h"
#include "googlesql/public/types/type_factory.h"
#include "googlesql/public/value.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/ret_check.h"
#include "googlesql/base/status_macros.h"
#include "googlesql/base/testing/status_matchers.h"
#include "tests/common/proto_matchers.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "backend/schema/catalog/schema.h"
#include "tests/common/schema_constructor.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {
namespace {

using database_api::DatabaseDialect::GOOGLE_STANDARD_SQL;
using database_api::DatabaseDialect::POSTGRESQL;
using googlesql::values::String;
using ::testing::Not;
using googlesql_base::testing::IsOk;

class FunctionCatalogTest : public testing::Test {
 protected:
  std::unique_ptr<const Schema> MakeSchema(
      std::vector<std::string> statements,
      database_api::DatabaseDialect dialect = GOOGLE_STANDARD_SQL) {
    auto schema =
        test::CreateSchemaFromDDL(statements, &type_factory_, "", dialect);
    GOOGLESQL_EXPECT_OK(schema.status());
    return *std::move(schema);
  }

  std::unique_ptr<FunctionCatalog> MakeCatalog(const Schema* schema) {
    return std::make_unique<FunctionCatalog>(
        &type_factory_, kCloudSpannerEmulatorFunctionCatalogName, schema);
  }

  static absl::StatusOr<googlesql::Value> Call(const FunctionCatalog& catalog,
                                               const std::string& name,
                                               googlesql::Value argument) {
    const googlesql::Function* function = nullptr;
    catalog.GetFunction(name, &function);
    GOOGLESQL_RET_CHECK_NE(function, nullptr);
    GOOGLESQL_ASSIGN_OR_RETURN(
        auto evaluator,
        function->GetFunctionEvaluatorFactory()(function->signatures()[0]));
    return evaluator({argument});
  }

  googlesql::TypeFactory type_factory_;
};

TEST_F(FunctionCatalogTest, BuiltInFunctionsAreShared) {
  auto first = MakeCatalog(nullptr);
  auto second = MakeCatalog(nullptr);
  const googlesql::Function* function = nullptr;
  first->GetFunction("concat", &function);
  ASSERT_NE(function, nullptr);
  const googlesql::Function* same_function = nullptr;
  second->GetFunction("CONCAT", &same_function);
  EXPECT_EQ(same_function, function);
}

TEST_F(FunctionCatalogTest, SequencesBelongToOneSchema) {
  auto with_sequence = MakeSchema(
      {"CREATE SEQUENCE S OPTIONS (sequence_kind = 'bit_reversed_positive')"});
  auto without_sequence = MakeSchema({});
  auto first = MakeCatalog(with_sequence.get());
  auto second = MakeCatalog(without_sequence.get());

  EXPECT_THAT(Call(*first, "get_next_sequence_value", String("S")), IsOk());
  EXPECT_THAT(Call(*second, "get_next_sequence_value", String("S")),
              Not(IsOk()));

  second->SetLatestSchema(with_sequence.get());
  EXPECT_THAT(Call(*second, "get_next_sequence_value", String("S")), IsOk());
}

TEST_F(FunctionCatalogTest, EachSchemaKeepsItsTimeZone) {
  auto utc = MakeSchema(
      {"ALTER DATABASE db SET spanner.default_time_zone = 'UTC'"}, POSTGRESQL);
  auto kolkata = MakeSchema(
      {"ALTER DATABASE db SET spanner.default_time_zone = 'Asia/Kolkata'"},
      POSTGRESQL);
  auto first = MakeCatalog(utc.get());
  auto second = MakeCatalog(kolkata.get());
  const std::string name = "pg.cast_to_timestamp";
  const googlesql::Value local_time = String("2026-01-01 12:00:00");

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(googlesql::Value in_utc,
                                 Call(*first, name, local_time));
  GOOGLESQL_ASSERT_OK_AND_ASSIGN(googlesql::Value in_kolkata,
                                 Call(*second, name, local_time));
  EXPECT_EQ(in_utc.ToTime() - in_kolkata.ToTime(),
            absl::Hours(5) + absl::Minutes(30));
}

TEST_F(FunctionCatalogTest, ListsEachFunctionOnce) {
  auto catalog = MakeCatalog(nullptr);
  absl::flat_hash_set<const googlesql::Function*> functions;
  catalog->GetFunctions(&functions);
  int next_sequence_value = 0;
  for (const googlesql::Function* function : functions) {
    if (function->Name() == "get_next_sequence_value") ++next_sequence_value;
  }
  EXPECT_EQ(next_sequence_value, 1);
  EXPECT_GT(functions.size(), 400);
}

TEST_F(FunctionCatalogTest, CatalogsCanBeBuiltInParallel) {
  auto schema = MakeSchema({});
  auto pg_schema = MakeSchema({}, POSTGRESQL);
  std::vector<std::thread> threads;
  for (int i = 0; i < 16; ++i) {
    threads.emplace_back([&, i] {
      auto catalog = MakeCatalog(i % 2 == 0 ? schema.get() : pg_schema.get());
      const googlesql::Function* function = nullptr;
      catalog->GetFunction("concat", &function);
      EXPECT_NE(function, nullptr);
      absl::flat_hash_set<const googlesql::Function*> functions;
      catalog->GetFunctions(&functions);
      EXPECT_GT(functions.size(), 400);
    });
  }
  for (std::thread& thread : threads) thread.join();
}

}  // namespace
}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
