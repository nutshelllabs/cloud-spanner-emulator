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

#include "common/config.h"

#include <cstdint>
#include <string>

#include "absl/flags/flag.h"
#include "absl/time/time.h"

ABSL_FLAG(std::string, host_port, "localhost:10007",
          "Emulator host IP and port that serves Cloud Spanner gRPC requests.");

ABSL_FLAG(bool, log_requests, false,
          "If true, gRPC request and response messages are streamed to the "
          "INFO log. This switch is intended for emulator debugging.");

ABSL_FLAG(
    bool, enable_fault_injection, false,
    "If true, the emulator will inject faults to allow testing application "
    "error handling behavior. For instance, transaction Commits may be aborted "
    "to facilitate application abort-retry testing.");

ABSL_FLAG(bool, disable_query_null_filtered_index_check, false,
          "If true, then queries that use NULL_FILTERED indexes will be "
          "answered. Please test all queries using null filtered indexes "
          "against production Cloud Spanner before disabling this check."
          "\n"
          "Please consider using the query hint "
          "`@{spanner_emulator.disable_query_null_filtered_index_check=true}` "
          "to disable this check per query, instead of disabling this check "
          "for all the queries at once.");

ABSL_FLAG(bool, disable_query_key_filter_pushdown, false,
          "If true, a query scan reads every row of a table and leaves all "
          "filtering to the query evaluator, instead of narrowing the read to "
          "the primary keys its equality and IN filters allow. Intended for "
          "comparing query results against a whole-table read.");

ABSL_FLAG(
    int, abort_current_transaction_probability, 20,
    "The probability that the emulator will try to abort the current "
    "transaction if a new transaction is requested. A higher value gives "
    "higher priority to new transactions. A lower value gives higher priority "
    "to the current transaction. A value of zero means that the emulator will "
    "never abort the current transaction.");

ABSL_FLAG(absl::Duration, idle_transaction_timeout, absl::Seconds(10),
          "Other transactions can take the locks of a read-write transaction "
          "that has had no request for this long, whatever "
          "abort_current_transaction_probability says.");

ABSL_FLAG(int64_t, max_intermediate_byte_size, int64_t{4} << 30,
          "Upper bound on the bytes a single query may hold in intermediate "
          "results such as join, sort and WITH materializations. The "
          "reference evaluator counts every copy of a value at its full "
          "logical size, so this runs well ahead of process memory.");

namespace google {
namespace spanner {
namespace emulator {
namespace config {

std::string grpc_host_port() { return absl::GetFlag(FLAGS_host_port); }

bool should_log_requests() { return absl::GetFlag(FLAGS_log_requests); }

bool fault_injection_enabled() {
  return absl::GetFlag(FLAGS_enable_fault_injection);
}

bool disable_query_null_filtered_index_check() {
  return absl::GetFlag(FLAGS_disable_query_null_filtered_index_check);
}

bool disable_query_key_filter_pushdown() {
  return absl::GetFlag(FLAGS_disable_query_key_filter_pushdown);
}

int abort_current_transaction_probability() {
  return absl::GetFlag(FLAGS_abort_current_transaction_probability);
}

void set_abort_current_transaction_probability(int probability) {
  absl::SetFlag(&FLAGS_abort_current_transaction_probability, probability);
}

absl::Duration idle_transaction_timeout() {
  return absl::GetFlag(FLAGS_idle_transaction_timeout);
}

void set_idle_transaction_timeout(absl::Duration timeout) {
  absl::SetFlag(&FLAGS_idle_transaction_timeout, timeout);
}

int64_t max_intermediate_byte_size() {
  return absl::GetFlag(FLAGS_max_intermediate_byte_size);
}

}  // namespace config
}  // namespace emulator
}  // namespace spanner
}  // namespace google
