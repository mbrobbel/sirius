/*
 * Copyright 2026, Sirius Contributors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "../operator/operator_test_utils.hpp"
#include "op/input_free_operator_data.hpp"
#include "op/operator_runtime_stats.hpp"
#include "op/partition/partition_spec.hpp"
#include "op/scan/scan_output_operator_data.hpp"
#include "op/sirius_physical_operator.hpp"
#include "op/sirius_physical_operator_type.hpp"
#include "op/sirius_physical_partition.hpp"
#include "pipeline/gpu_pipeline_task.hpp"
#include "pipeline/sirius_pipeline.hpp"
#include "sirius_context.hpp"
#include "sirius_engine.hpp"

#include <catch.hpp>
#include <duckdb/main/connection.hpp>
#include <utils/dynamic_filter_test_utils.hpp>
#include <utils/pipeline_conversion_test_utils.hpp>
#include <utils/sirius_test_env.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

using sirius::op::batch_summary;
using sirius::op::operator_run_sample;
using sirius::op::operator_runtime_stats;
using sirius::op::operator_runtime_totals;
using sirius::op::sirius_physical_operator;
using sirius::op::SiriusPhysicalOperatorType;
using sirius::pipeline::batch_census;
using summary_mode = batch_census::summary_mode;
using sirius::test::scoped_setting;

std::uint64_t representation_bytes(std::shared_ptr<cucascade::data_batch> const& batch)
{
  return batch->to_read_only().get_data()->get_size_in_bytes();
}

std::shared_ptr<cucascade::data_batch> int_batch(std::vector<std::int32_t> const& values)
{
  return sirius::test::operator_utils::make_numeric_batch<std::int32_t>(
    *sirius::test::operator_utils::get_default_gpu_space(), values, cudf::type_id::INT32);
}

}  // namespace

// ============================================================================
// operator_runtime_stats
// ============================================================================

TEST_CASE("operator_runtime_stats sums concurrent samples exactly",
          "[operator_runtime_stats][pipeline]")
{
  constexpr std::uint64_t threads            = 8;
  constexpr std::uint64_t samples_per_thread = 1000;

  operator_runtime_stats stats;
  std::vector<std::thread> workers;
  for (std::uint64_t t = 0; t < threads; ++t) {
    workers.emplace_back([&stats, t] {
      for (std::uint64_t i = 0; i < samples_per_thread; ++i) {
        operator_run_sample sample{.busy            = std::chrono::nanoseconds{i},
                                   .output          = std::nullopt,
                                   .task_peak_bytes = t * samples_per_thread + i};
        // Every tenth sample has a non-pipelineable output.
        if (i % 10 != 0) { sample.output = batch_summary{.rows = 3, .batches = 1, .bytes = 7}; }
        stats.record(sample);
        stats.record_input_prep(std::chrono::nanoseconds{2});
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }

  constexpr auto samples       = threads * samples_per_thread;
  constexpr auto with_output   = threads * (samples_per_thread - samples_per_thread / 10);
  constexpr auto busy_per_task = samples_per_thread * (samples_per_thread - 1) / 2;
  auto const totals            = stats.totals();
  CHECK(totals.tasks == samples);
  CHECK(totals.busy == std::chrono::nanoseconds{threads * busy_per_task});
  CHECK(totals.max_task_busy == std::chrono::nanoseconds{samples_per_thread - 1});
  CHECK(totals.output ==
        batch_summary{.rows = 3 * with_output, .batches = with_output, .bytes = 7 * with_output});
  CHECK(totals.max_task_peak_bytes == samples - 1);
  CHECK(totals.input_prep == std::chrono::nanoseconds{2 * samples});
}

TEST_CASE("operator_runtime_stats keeps the largest task peak from either source",
          "[operator_runtime_stats][pipeline]")
{
  operator_runtime_stats stats;
  stats.record({.busy = std::chrono::nanoseconds{1}, .output = std::nullopt, .task_peak_bytes = 5});
  stats.record_task_peak(9);
  stats.record_task_peak(7);
  auto const totals = stats.totals();
  CHECK(totals.tasks == 1);
  CHECK(totals.max_task_peak_bytes == 9);
}

TEST_CASE("operator_runtime_stats saturates output bytes", "[operator_runtime_stats][pipeline]")
{
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  operator_runtime_stats stats;
  for (int i = 0; i < 2; ++i) {
    stats.record({.busy            = std::chrono::nanoseconds{0},
                  .output          = batch_summary{.rows = 1, .batches = 1, .bytes = max - 1},
                  .task_peak_bytes = 0});
  }
  CHECK(stats.totals().output.bytes == max);
}

// ============================================================================
// batch_census
// ============================================================================

TEST_CASE("batch_census summarizes pipelineable payloads", "[operator_runtime_stats][pipeline]")
{
  auto const a       = int_batch({1, 2, 3});
  auto const b       = int_batch({4, 5});
  auto const a_bytes = representation_bytes(a);
  auto const b_bytes = representation_bytes(b);

  SECTION("a routed broadcast counts its repeated batch once")
  {
    sirius::op::routed_operator_data routed({a, a, b}, {0, 1, 0});
    auto const census = batch_census::of(routed, summary_mode::distinct_batches);
    REQUIRE(census.has_value());
    CHECK(census->num_batches() == 3);
    CHECK(census->batch_rows() == "3  3  2  ");
    CHECK(census->total_bytes() == 2 * a_bytes + b_bytes);
    CHECK(census->summary() == batch_summary{.rows = 5, .batches = 2, .bytes = a_bytes + b_bytes});
  }

  SECTION("skipping the summary keeps the trace fields")
  {
    sirius::op::routed_operator_data routed({a, a, b}, {0, 1, 0});
    auto const census = batch_census::of(routed, summary_mode::skip);
    REQUIRE(census.has_value());
    CHECK(census->num_batches() == 3);
    CHECK(census->batch_rows() == "3  3  2  ");
    CHECK(census->total_bytes() == 2 * a_bytes + b_bytes);
    CHECK_FALSE(census->summary().has_value());
  }

  SECTION("partitioned data")
  {
    sirius::op::partitioned_operator_data partitioned({a, b});
    auto const census = batch_census::of(partitioned, summary_mode::distinct_batches);
    REQUIRE(census.has_value());
    CHECK(census->summary() == batch_summary{.rows = 5, .batches = 2, .bytes = a_bytes + b_bytes});
  }

  SECTION("scan output")
  {
    sirius::op::scan::scan_output_operator_data scan_output(a);
    auto const census = batch_census::of(scan_output, summary_mode::distinct_batches);
    REQUIRE(census.has_value());
    CHECK(census->summary() == batch_summary{.rows = 3, .batches = 1, .bytes = a_bytes});
  }

  SECTION("an empty payload is summarized as empty")
  {
    sirius::op::pipelineable_operator_data empty;
    auto const census = batch_census::of(empty, summary_mode::distinct_batches);
    REQUIRE(census.has_value());
    CHECK(census->num_batches() == 0);
    CHECK(census->batch_rows().empty());
    CHECK(census->summary() == batch_summary{});
  }

  SECTION("non-pipelineable data is not counted")
  {
    sirius::op::input_free_operator_data input_free(0);
    CHECK_FALSE(batch_census::of(input_free, summary_mode::distinct_batches).has_value());
  }
}

// ============================================================================
// Integration: counters recorded by a real query
// ============================================================================

namespace {

using query_window = duckdb::SiriusContext::StandaloneQueryScope;

fs::path integration_db_path()
{
#ifdef SIRIUS_PROJECT_ROOT
  return fs::path(SIRIUS_PROJECT_ROOT) / "test/cpp/integration/data/duckdb/integration.duckdb";
#else
  return fs::path(__FILE__).parent_path().parent_path() /
         "integration/data/duckdb/integration.duckdb";
#endif
}

void run_ok(duckdb::Connection& con, std::string const& sql)
{
  auto result = con.Query(sql);
  REQUIRE(result);
  INFO(sql);
  REQUIRE_FALSE(result->HasError());
}

//! Counts the rows of @p query on DuckDB's CPU path.
std::uint64_t count_of(duckdb::Connection& con, std::string const& query)
{
  scoped_setting cpu(con, "gpu_execution", false);
  auto result = con.Query("SELECT count(*) FROM (" + query + ") t");
  REQUIRE(result);
  INFO(query);
  REQUIRE_FALSE(result->HasError());
  return static_cast<std::uint64_t>(result->Collection().GetValue(0, 0).GetValue<std::int64_t>());
}

struct observed_operator {
  SiriusPhysicalOperatorType type = SiriusPhysicalOperatorType::INVALID;
  //! Scheduled pipelines whose operators include this one.
  std::size_t pipelines = 0;
  //! Whether it is the first operator of some pipeline.
  bool leads_pipeline = false;
  //! Index in observed_run::executed of children[0], when that one is executed.
  std::optional<std::size_t> producer;
  operator_runtime_totals totals;
  //! For a PARTITION: its resolved layout, and the type of its nearest non-CONCAT ancestor.
  std::optional<sirius::op::partition_mode> partition_mode;
  std::size_t partition_destinations = 0;
  std::optional<SiriusPhysicalOperatorType> consumer;
};

//! The counters of every operator of one query, read after execution.
struct observed_run {
  //! Operators of the scheduled pipelines.
  std::vector<observed_operator> executed;
  //! Operators of the plan tree that are in no scheduled pipeline.
  std::vector<observed_operator> unscheduled;
  std::uint64_t result_rows = 0;
  //! Operator entries counted by the GPU task OOM injection; zero when it is off.
  std::uint64_t injected_oom_attempts = 0;

  [[nodiscard]] std::vector<observed_operator const*> executed_of(
    SiriusPhysicalOperatorType type) const
  {
    std::vector<observed_operator const*> matches;
    for (auto const& op : executed) {
      if (op.type == type) { matches.push_back(&op); }
    }
    return matches;
  }

  [[nodiscard]] std::uint64_t scan_rows() const
  {
    std::uint64_t rows = 0;
    for (auto const& op : executed) {
      if (op.type == SiriusPhysicalOperatorType::GPU_SCAN ||
          op.type == SiriusPhysicalOperatorType::TABLE_SCAN) {
        rows += op.totals.output.rows;
      }
    }
    return rows;
  }

  //! Type and output rows of every executed operator, in plan order.
  [[nodiscard]] std::vector<std::pair<SiriusPhysicalOperatorType, std::uint64_t>> types_and_rows()
    const
  {
    std::vector<std::pair<SiriusPhysicalOperatorType, std::uint64_t>> result;
    for (auto const& op : executed) {
      result.emplace_back(op.type, op.totals.output.rows);
    }
    return result;
  }

  //! Executed PARTITIONs that feed a hash join with the given layout.
  [[nodiscard]] std::vector<observed_operator const*> join_partitions(
    sirius::op::partition_mode mode) const
  {
    std::vector<observed_operator const*> matches;
    for (auto const* op : executed_of(SiriusPhysicalOperatorType::PARTITION)) {
      if (op->consumer == SiriusPhysicalOperatorType::HASH_JOIN && op->partition_mode == mode) {
        matches.push_back(op);
      }
    }
    return matches;
  }

  //! Runs @p query on the engine and reads every operator's counters before the plan is freed.
  static observed_run of(duckdb::Connection& con, std::string const& query)
  {
    auto sirius_ctx = con.context->registered_state->Get<duckdb::SiriusContext>("sirius_state");
    REQUIRE(sirius_ctx != nullptr);
    query_window window(*sirius_ctx, *con.context, "operator_runtime_stats");
    observed_run run;
    sirius::test::with_initialized_engine(
      con,
      query,
      [&](sirius::sirius_engine& engine) {
        std::vector<sirius_physical_operator*> executed;
        auto index_of = [&](sirius_physical_operator const* op) -> std::optional<std::size_t> {
          for (std::size_t i = 0; i < executed.size(); ++i) {
            if (executed[i] == op) { return i; }
          }
          return std::nullopt;
        };
        // execute() consumes the scheduled pipelines.
        for (auto const& pipeline : engine.new_scheduled) {
          auto operators = pipeline->get_operators();
          for (std::size_t position = 0; position < operators.size(); ++position) {
            auto* op   = &operators[position].get();
            auto index = index_of(op);
            if (!index) {
              executed.push_back(op);
              run.executed.push_back({.type = op->type});
              index = executed.size() - 1;
            }
            run.executed[*index].pipelines += 1;
            if (position == 0) { run.executed[*index].leads_pipeline = true; }
          }
        }

        std::vector<sirius_physical_operator const*> unscheduled;
        std::set<sirius_physical_operator const*> visited;
        std::vector<sirius_physical_operator const*> pending{engine.sirius_physical_plan.get()};
        while (!pending.empty()) {
          auto const* op = pending.back();
          pending.pop_back();
          if (!visited.insert(op).second) { continue; }
          if (!index_of(op)) { unscheduled.push_back(op); }
          for (auto const& child : op->get_children()) {
            pending.push_back(&child.get());
          }
        }

        engine.execute();
        auto result = engine.get_result();
        REQUIRE(result != nullptr);
        REQUIRE_FALSE(result->HasError());
        run.result_rows = result->RowCount();
        if (auto completion = sirius_ctx->window_completion(window.query_id())) {
          run.injected_oom_attempts = completion->injected_oom_attempts.load();
        }

        for (std::size_t i = 0; i < executed.size(); ++i) {
          auto& observed  = run.executed[i];
          observed.totals = executed[i]->runtime_stats().totals();
          if (!executed[i]->children.empty()) {
            observed.producer = index_of(executed[i]->children[0].get());
          }
          if (auto const* partition =
                dynamic_cast<sirius::op::sirius_physical_partition const*>(executed[i])) {
            if (auto const layout = partition->layout()) {
              observed.partition_mode         = layout->mode;
              observed.partition_destinations = layout->placement->num_partitions();
            }
            auto const* consumer = partition->get_parent_op();
            while (consumer != nullptr && consumer->type == SiriusPhysicalOperatorType::CONCAT) {
              consumer = consumer->get_parent_op();
            }
            if (consumer != nullptr) { observed.consumer = consumer->type; }
          }
        }
        for (auto const* op : unscheduled) {
          run.unscheduled.push_back({.type = op->type, .totals = op->runtime_stats().totals()});
        }
      },
      window.query_id());
    window.finish();
    return run;
  }
};

//! A connection to @p env with the integration TPC-H database in use.
std::unique_ptr<duckdb::Connection> tpch_connection(sirius::test::shared_test_env& env)
{
  if (!env.is_active()) { env.resume(); }
  auto con     = std::make_unique<duckdb::Connection>(env.make_connection());
  auto db_path = integration_db_path();
  REQUIRE(fs::exists(db_path));
  run_ok(*con, "ATTACH IF NOT EXISTS '" + db_path.string() + "' AS tpch (READ_ONLY)");
  run_ok(*con, "USE tpch");
  return con;
}

//! Checks the invariants every run must hold, whatever its plan. Returns how many PARTITION row
//! counts it compared with their producer's.
std::size_t check_common_invariants(observed_run const& run, std::uint64_t expected_result_rows)
{
  CHECK(run.result_rows == expected_result_rows);
  auto const collectors = run.executed_of(SiriusPhysicalOperatorType::RESULT_COLLECTOR);
  REQUIRE(collectors.size() == 1);
  CHECK(collectors.front()->totals.output.rows == expected_result_rows);

  for (auto const& op : run.unscheduled) {
    INFO("unscheduled " << sirius::op::SiriusPhysicalOperatorToString(op.type));
    CHECK(op.totals == operator_runtime_totals{});
  }

  bool any_task_peak = false;
  for (auto const& op : run.executed) {
    INFO(sirius::op::SiriusPhysicalOperatorToString(op.type));
    // Every operator belongs to exactly one scheduled pipeline.
    CHECK(op.pipelines == 1);
    if (op.totals.output.rows > 0) {
      CHECK(op.totals.output.bytes > 0);
      CHECK(op.totals.output.batches > 0);
    }
    any_task_peak = any_task_peak || op.totals.max_task_peak_bytes > 0;
  }
  CHECK(any_task_peak);

  // A partition emits exactly the rows its producer gave it, which runs in this pipeline only; a
  // broadcast must not count its batch once per destination.
  std::size_t compared = 0;
  for (auto const* partition : run.executed_of(SiriusPhysicalOperatorType::PARTITION)) {
    if (!partition->producer) { continue; }
    auto const& producer = run.executed[*partition->producer];
    INFO("PARTITION fed by " << sirius::op::SiriusPhysicalOperatorToString(producer.type));
    CHECK(partition->totals.output.rows == producer.totals.output.rows);
    ++compared;
  }
  return compared;
}

//! Output rows of the run's only hash join.
std::uint64_t hash_join_rows(observed_run const& run)
{
  auto const joins = run.executed_of(SiriusPhysicalOperatorType::HASH_JOIN);
  REQUIRE(joins.size() == 1);
  return joins.front()->totals.output.rows;
}

constexpr char const* kFilterQuery =
  "SELECT l_orderkey, l_linenumber FROM lineitem WHERE l_orderkey + l_linenumber > 1000";

}  // namespace

TEST_CASE("Executed operators record runtime statistics",
          "[integration][operator_runtime_stats][pipeline]")
{
  REQUIRE(sirius::test::g_integration_env != nullptr);
  auto con = tpch_connection(*sirius::test::g_integration_env);
  scoped_setting no_dynamic_filter(*con, "enable_dynamic_filter", false);
  auto const lineitem_rows = count_of(*con, "SELECT * FROM lineitem");
  REQUIRE(lineitem_rows > 0);

  SECTION("a filter query counts scan and filter rows exactly")
  {
    auto const filtered_rows = count_of(*con, kFilterQuery);
    auto const run           = observed_run::of(*con, kFilterQuery);
    check_common_invariants(run, filtered_rows);
    CHECK(run.scan_rows() == lineitem_rows);

    auto const filters = run.executed_of(SiriusPhysicalOperatorType::FILTER);
    REQUIRE(filters.size() == 1);
    CHECK(filters.front()->totals.output.rows == filtered_rows);

    for (auto const& op : run.executed) {
      INFO(sirius::op::SiriusPhysicalOperatorToString(op.type));
      CHECK(op.totals.tasks > 0);
      CHECK(op.totals.busy >= op.totals.max_task_busy);
      if (op.leads_pipeline) { CHECK(op.totals.input_prep > std::chrono::nanoseconds{0}); }
    }
  }

  SECTION("a grouped aggregate runs every scheduled operator")
  {
    auto const query = "SELECT l_returnflag, sum(l_quantity) FROM lineitem GROUP BY l_returnflag";
    auto const run   = observed_run::of(*con, query);
    check_common_invariants(run, count_of(*con, query));
    CHECK(run.scan_rows() == lineitem_rows);
    for (auto const& op : run.executed) {
      INFO(sirius::op::SiriusPhysicalOperatorToString(op.type));
      CHECK(op.totals.tasks > 0);
    }
  }

  SECTION("routing-only CTE scans record nothing")
  {
    auto const query =
      "WITH t AS MATERIALIZED (SELECT n_nationkey, n_regionkey FROM nation) "
      "SELECT a.n_nationkey AS x, b.n_nationkey AS y FROM t a JOIN t b ON a.n_regionkey = "
      "b.n_regionkey";
    auto const run = observed_run::of(*con, query);
    check_common_invariants(run, count_of(*con, query));
    std::size_t cte_scans = 0;
    for (auto const& op : run.unscheduled) {
      if (op.type == SiriusPhysicalOperatorType::CTE_SCAN) { ++cte_scans; }
    }
    CHECK(cte_scans > 0);
    CHECK(run.executed_of(SiriusPhysicalOperatorType::CTE_SCAN).empty());
  }

  // The injection fails the first operator entries of any task, usually index 0 of the first
  // tasks. A failure in a later operator is covered by the gpu_pipeline_task history tests.
  SECTION("OOM retries do not change the recorded tasks or rows")
  {
    auto const baseline = observed_run::of(*con, kFilterQuery);
    REQUIRE(baseline.injected_oom_attempts == 0);
    observed_run injected;
    {
      scoped_setting backoff(*con, "sirius_test_gpu_task_retry_backoff_ms", 0);
      scoped_setting oom(*con, "sirius_test_inject_gpu_task_oom", 2);
      injected = observed_run::of(*con, kFilterQuery);
    }
    // The first two entries failed, so the query completed only through retries.
    REQUIRE(injected.injected_oom_attempts > 2);
    CHECK(injected.result_rows == baseline.result_rows);
    // Task counts follow scan chunking, which may differ between runs; rows may not.
    CHECK(injected.types_and_rows() == baseline.types_and_rows());
    // Every operator entry counts as an attempt; the two failed entries record no task.
    std::uint64_t recorded_tasks = 0;
    for (auto const& op : injected.executed) {
      INFO(sirius::op::SiriusPhysicalOperatorToString(op.type));
      CHECK(op.totals.tasks > 0);
      recorded_tasks += op.totals.tasks;
    }
    CHECK(recorded_tasks <= injected.injected_oom_attempts - 2);
  }
}

TEST_CASE("Runtime statistics on two GPUs count each row once",
          "[integration][multi_gpu][operator_runtime_stats][pipeline]")
{
  if (!sirius::test::has_gpus(2)) { return; }
  REQUIRE(sirius::test::g_integration_env_2gpu != nullptr);
  auto con = tpch_connection(*sirius::test::g_integration_env_2gpu);
  scoped_setting no_dynamic_filter(*con, "enable_dynamic_filter", false);
  auto const table_rows = [&](char const* table) {
    return count_of(*con, std::string("SELECT * FROM ") + table);
  };

  SECTION("a partitioned hash join")
  {
    // Small tables broadcast unless BUILD_PROBE is ruled out; small partitions make several.
    scoped_setting no_broadcast(*con, "max_broadcast_join_size", 0);
    scoped_setting no_build_probe(*con, "max_build_hash_table_bytes", 1);
    scoped_setting partitions(*con, "hash_partition_bytes", 65536);
    auto const join = "SELECT o_orderpriority FROM orders JOIN lineitem ON o_orderkey = l_orderkey";
    auto const query = std::string("SELECT o_orderpriority, count(*) FROM (") + join +
                       ") j GROUP BY o_orderpriority";
    auto const run = observed_run::of(*con, query);
    CHECK(check_common_invariants(run, count_of(*con, query)) > 0);
    auto const hashed = run.join_partitions(sirius::op::partition_mode::hash);
    REQUIRE_FALSE(hashed.empty());
    for (auto const* partition : hashed) {
      CHECK(partition->partition_destinations > 1);
    }
    CHECK(hash_join_rows(run) == count_of(*con, join));
    CHECK(run.scan_rows() == table_rows("orders") + table_rows("lineitem"));
  }

  SECTION("a broadcast join")
  {
    scoped_setting broadcast(*con, "max_broadcast_join_size", 1000000000000);
    auto const join  = "SELECT n_name FROM customer JOIN nation ON c_nationkey = n_nationkey";
    auto const query = std::string("SELECT n_name, count(*) FROM (") + join + ") j GROUP BY n_name";
    auto const run   = observed_run::of(*con, query);
    CHECK(check_common_invariants(run, count_of(*con, query)) > 0);
    auto const broadcasts = run.join_partitions(sirius::op::partition_mode::broadcast);
    REQUIRE_FALSE(broadcasts.empty());
    for (auto const* partition : broadcasts) {
      // Fans out, and still emits its producer's rows once.
      CHECK(partition->partition_destinations > 1);
      REQUIRE(partition->producer.has_value());
      auto const& producer = run.executed[*partition->producer];
      CHECK(partition->totals.output.rows > 0);
      CHECK(partition->totals.output.rows == producer.totals.output.rows);
    }
    CHECK(hash_join_rows(run) == count_of(*con, join));
    CHECK(run.scan_rows() == table_rows("customer") + table_rows("nation"));
  }

  SECTION("a merged group-by")
  {
    auto const query =
      "SELECT l_returnflag, l_linestatus, sum(l_quantity) FROM lineitem "
      "GROUP BY l_returnflag, l_linestatus";
    auto const run = observed_run::of(*con, query);
    check_common_invariants(run, count_of(*con, query));
    CHECK(run.scan_rows() == table_rows("lineitem"));
  }
}
