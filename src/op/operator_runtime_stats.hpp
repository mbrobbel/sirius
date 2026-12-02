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

#pragma once

#include "memory/size_arithmetic.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace sirius::op {

/// Rows, distinct batches and GPU representation bytes of one operator payload.
struct batch_summary {
  std::uint64_t rows    = 0;
  std::uint64_t batches = 0;
  std::uint64_t bytes   = 0;

  friend bool operator==(batch_summary const&, batch_summary const&) = default;
};

/// What one successful operator execution in one task produced.
struct operator_run_sample {
  /// From before input restoration to after the task stream synchronized. Excludes sink() and work
  /// on other streams.
  std::chrono::nanoseconds busy{0};
  /// nullopt when the output is not pipelineable.
  std::optional<batch_summary> output;
  /// The task's allocation high-water mark so far, including input preparation and the task's
  /// earlier operators.
  std::size_t task_peak_bytes = 0;
};

/// A snapshot of operator_runtime_stats.
struct operator_runtime_totals {
  /// Successful execute() calls.
  std::uint64_t tasks = 0;
  std::chrono::nanoseconds busy{0};
  std::chrono::nanoseconds max_task_busy{0};
  batch_summary output;
  std::uint64_t max_task_peak_bytes = 0;
  std::chrono::nanoseconds input_prep{0};

  friend bool operator==(operator_runtime_totals const&, operator_runtime_totals const&) = default;
};

/**
 * @brief Execution counters of one operator instance, summed over every task and GPU that ran it.
 *
 * Written concurrently by tasks with relaxed atomics; read once execution has quiesced. Never
 * reset: operator instances are per execution.
 */
class operator_runtime_stats {
 public:
  operator_runtime_stats()                                         = default;
  operator_runtime_stats(operator_runtime_stats const&)            = delete;
  operator_runtime_stats& operator=(operator_runtime_stats const&) = delete;

  void record(operator_run_sample const& sample) noexcept
  {
    auto const busy = nanoseconds_of(sample.busy);
    _tasks.fetch_add(1, std::memory_order_relaxed);
    _busy_ns.fetch_add(busy, std::memory_order_relaxed);
    store_max(_max_ns, busy);
    record_task_peak(sample.task_peak_bytes);
    if (sample.output) {
      _rows_out.fetch_add(sample.output->rows, std::memory_order_relaxed);
      _batches_out.fetch_add(sample.output->batches, std::memory_order_relaxed);
      add_saturating(_bytes_out, sample.output->bytes);
    }
  }

  /// A task's allocation high-water mark, for a task this operator is the sink of.
  void record_task_peak(std::size_t bytes) noexcept { store_max(_max_task_peak_bytes, bytes); }

  /// Time a task spent making its input GPU-resident before this, its first operator, ran.
  void record_input_prep(std::chrono::nanoseconds prep) noexcept
  {
    _input_prep_ns.fetch_add(nanoseconds_of(prep), std::memory_order_relaxed);
  }

  [[nodiscard]] operator_runtime_totals totals() const noexcept
  {
    return {
      .tasks               = _tasks.load(std::memory_order_relaxed),
      .busy                = std::chrono::nanoseconds{_busy_ns.load(std::memory_order_relaxed)},
      .max_task_busy       = std::chrono::nanoseconds{_max_ns.load(std::memory_order_relaxed)},
      .output              = {.rows    = _rows_out.load(std::memory_order_relaxed),
                              .batches = _batches_out.load(std::memory_order_relaxed),
                              .bytes   = _bytes_out.load(std::memory_order_relaxed)},
      .max_task_peak_bytes = _max_task_peak_bytes.load(std::memory_order_relaxed),
      .input_prep = std::chrono::nanoseconds{_input_prep_ns.load(std::memory_order_relaxed)},
    };
  }

 private:
  /// Negative durations count as zero.
  static std::uint64_t nanoseconds_of(std::chrono::nanoseconds duration) noexcept
  {
    return duration.count() > 0 ? static_cast<std::uint64_t>(duration.count()) : 0;
  }

  static void add_saturating(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept
  {
    auto current = target.load(std::memory_order_relaxed);
    while (!target.compare_exchange_weak(
      current, memory::saturating_add(current, value), std::memory_order_relaxed)) {}
  }

  static void store_max(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept
  {
    auto current = target.load(std::memory_order_relaxed);
    while (value > current &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
  }

  std::atomic<std::uint64_t> _tasks{0};
  std::atomic<std::uint64_t> _busy_ns{0};
  std::atomic<std::uint64_t> _max_ns{0};
  std::atomic<std::uint64_t> _rows_out{0};
  std::atomic<std::uint64_t> _batches_out{0};
  std::atomic<std::uint64_t> _bytes_out{0};
  std::atomic<std::uint64_t> _max_task_peak_bytes{0};
  std::atomic<std::uint64_t> _input_prep_ns{0};
};

}  // namespace sirius::op
