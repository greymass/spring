#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>

namespace eosio::chain {
struct signed_block;
}

namespace eosio::roborovski_writer {

constexpr size_t PENDING_WARN_HEIGHTS = 7200;

struct progress_sample {
   uint32_t committed    = 0;
   uint32_t target       = 0;
   double   elapsed_s    = 0;
   double   writer_s     = 0;
   double   commit_s     = 0;
   uint64_t blocks       = 0;
   uint64_t actions      = 0;
   uint64_t transactions = 0;
   uint64_t bytes        = 0;
   uint64_t glob         = 0;
};

// Same fields and order as coreindex's trace sync line, with the writer's own time in place of its worker rate and its commit time last.
std::string format_progress(const progress_sample& s);

// Transactions the block builder records: onblock plus every executed or soft failed receipt.
uint64_t stored_transaction_count(const chain::signed_block& block);

// Last block in the block log under blocks_dir from its index, or 0 when that cannot be read.
uint32_t block_log_end(const std::filesystem::path& blocks_dir);

// Frequency governors other than performance named by the cpu*/cpufreq/scaling_governor files under cpu_dir; empty when none can be read.
std::set<std::string> slow_cpu_governors(const std::filesystem::path& cpu_dir);

// Whether a live writer holding pending blocks above its commit warns that they await irreversibility, given the count it last warned at; a replay holds blocks between commits by design and never warns.
bool warn_pending(size_t pending, size_t warned, bool live);

} // namespace eosio::roborovski_writer
