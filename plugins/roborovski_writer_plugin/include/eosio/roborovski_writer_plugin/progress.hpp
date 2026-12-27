#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <utility>

namespace eosio::chain {
struct signed_block;
}

namespace eosio::roborovski_writer {

constexpr size_t PENDING_WARN_HEIGHTS = 7200;

struct build_counts {
   uint64_t blocks  = 0;
   uint64_t actions = 0;
   uint64_t bytes   = 0;
   uint64_t glob    = 0;

   void add(const build_counts& o) {
      blocks += o.blocks;
      actions += o.actions;
      bytes += o.bytes;
      glob = std::max(glob, o.glob);
   }
};

struct progress_sample {
   uint32_t     block        = 0;
   uint32_t     committed    = 0;
   uint32_t     target       = 0;
   double       elapsed_s    = 0;
   double       writer_s     = 0;
   double       commit_s     = 0;
   uint64_t     stored       = 0;
   uint64_t     applied      = 0;
   uint64_t     transactions = 0;
   build_counts built;
};

// Counts one log interval's blocks as the writer processes them, whenever they are committed.
class progress_meter {
public:
   // A block nodeos applied again that the store already holds.
   void stored(uint32_t block_num) {
      current.block = block_num;
      ++current.stored;
   }
   void applied(uint32_t block_num, uint64_t transactions) {
      current.block = block_num;
      ++current.applied;
      current.transactions += transactions;
   }
   // During a replay these arrive from the compressor's thread, up to its queue bound behind applied().
   void built(const build_counts& counts) { current.built.add(counts); }
   // Whether the interval has new blocks and none is built, so its averages are unknown.
   bool awaiting_build() const { return current.applied > 0 && current.built.blocks == 0; }

   // Returns the interval's counts and starts the next one; the block and the global sequence carry over.
   progress_sample take() {
      progress_sample next;
      next.block      = current.block;
      next.built.glob = current.built.glob;
      return std::exchange(current, next);
   }

private:
   progress_sample current;
};

// Same fields and order as coreindex's trace sync line, with the writer's own time in place of its worker rate, then its commit time and committed block.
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
