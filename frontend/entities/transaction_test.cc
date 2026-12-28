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

#include "frontend/entities/transaction.h"

#include <memory>
#include <thread>  // NOLINT
#include <utility>

#include "google/spanner/v1/transaction.pb.h"
#include "googlesql/public/value.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "tests/common/proto_matchers.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "backend/access/write.h"
#include "backend/database/database.h"
#include "backend/transaction/options.h"
#include "common/clock.h"
#include "common/config.h"
#include "frontend/entities/database.h"

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {
namespace {

using ::googlesql::values::Int64;
using ::googlesql_base::testing::StatusIs;

constexpr char kDatabaseUri[] =
    "projects/test-project/instances/test-instance/databases/test-database";

class TransactionTest : public testing::Test {
 protected:
  void SetUp() override {
    GOOGLESQL_ASSERT_OK_AND_ASSIGN(
        auto backend_database,
        backend::Database::Create(
            &clock_, kDatabaseUri,
            backend::SchemaChangeOperation{
                .statements = {"CREATE TABLE T (k INT64) PRIMARY KEY (k)"}}));
    database_ = std::make_shared<Database>(
        kDatabaseUri, std::move(backend_database), absl::Now());
  }

  std::unique_ptr<Transaction> CreateReadWrite() {
    auto backend_transaction =
        database_->backend()->CreateReadWriteTransaction({}, {});
    GOOGLESQL_EXPECT_OK(backend_transaction.status());
    google::spanner::v1::TransactionOptions options;
    options.mutable_read_write();
    return std::make_unique<Transaction>(
        *std::move(backend_transaction), database_->backend()->query_engine(),
        options, Transaction::Usage::kMultiUse, database_);
  }

  static backend::Mutation Insert(int key) {
    backend::Mutation mutation;
    mutation.AddWriteOp(backend::MutationOpType::kInsert, "T", {"k"},
                        {{Int64(key)}});
    return mutation;
  }

  static absl::Status Write(Transaction* transaction, int key) {
    return transaction->GuardedCall(Transaction::OpType::kDml, [&] {
      return transaction->Write(Insert(key));
    });
  }

  Clock clock_;
  std::shared_ptr<Database> database_;
};

TEST_F(TransactionTest, OnlyAnIdleTransactionLosesItsLocks) {
  const int probability = config::abort_current_transaction_probability();
  const absl::Duration timeout = config::idle_transaction_timeout();
  config::set_abort_current_transaction_probability(0);
  config::set_idle_transaction_timeout(absl::Milliseconds(50));
  absl::Cleanup restore = [=] {
    config::set_abort_current_transaction_probability(probability);
    config::set_idle_transaction_timeout(timeout);
  };

  auto holder = CreateReadWrite();
  GOOGLESQL_ASSERT_OK(Write(holder.get(), 1));

  // A request that computes for a long time after its last access to the table.
  absl::Notification started, finish;
  std::thread request([&] {
    GOOGLESQL_EXPECT_OK(
        holder->GuardedCall(Transaction::OpType::kSql, [&] {
          started.Notify();
          finish.WaitForNotification();
          return absl::OkStatus();
        }));
  });
  started.WaitForNotification();
  absl::SleepFor(absl::Milliseconds(200));
  EXPECT_THAT(Write(CreateReadWrite().get(), 2),
              StatusIs(absl::StatusCode::kAborted));
  finish.Notify();
  request.join();

  absl::SleepFor(absl::Milliseconds(200));
  GOOGLESQL_EXPECT_OK(Write(CreateReadWrite().get(), 2));
  EXPECT_THAT(holder->GuardedCall(Transaction::OpType::kCommit,
                                  [&] { return holder->Commit(); }),
              StatusIs(absl::StatusCode::kAborted));
}

// A backend transaction that no client drives has no request to wait for.
TEST_F(TransactionTest, ABackendTransactionNeverCountsAsIdle) {
  const int probability = config::abort_current_transaction_probability();
  const absl::Duration timeout = config::idle_transaction_timeout();
  config::set_abort_current_transaction_probability(0);
  config::set_idle_transaction_timeout(absl::ZeroDuration());
  absl::Cleanup restore = [=] {
    config::set_abort_current_transaction_probability(probability);
    config::set_idle_transaction_timeout(timeout);
  };

  GOOGLESQL_ASSERT_OK_AND_ASSIGN(
      auto holder, database_->backend()->CreateReadWriteTransaction({}, {}));
  GOOGLESQL_ASSERT_OK(holder->Write(Insert(1)));
  absl::SleepFor(absl::Milliseconds(10));
  EXPECT_THAT(Write(CreateReadWrite().get(), 2),
              StatusIs(absl::StatusCode::kAborted));
  GOOGLESQL_EXPECT_OK(holder->Commit());
}

}  // namespace
}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
