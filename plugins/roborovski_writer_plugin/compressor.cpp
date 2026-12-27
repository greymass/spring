#include <eosio/roborovski_writer_plugin/block_builder.hpp>
#include <eosio/roborovski_writer_plugin/compressor.hpp>
#include <eosio/roborovski_writer_plugin/fault.hpp>

#include <algorithm>
#include <utility>

namespace eosio::roborovski_writer {

compressor::compressor(size_t batch_size, size_t max_pending)
   : batch_size(std::min(batch_size, max_pending)), max_pending(max_pending) {
   if (!batch_size || !max_pending)
      throw writer_exception("compressor batch size and queue bound must be positive");
   ctx = ZSTD_createCCtx();
   if (!ctx)
      throw compression_exception("failed to create a zstd compression context");
   worker = std::thread([this] { run(); });
}

compressor::~compressor() {
   {
      std::lock_guard g(mutex);
      if (!batch.empty())
         queue.push_back(std::move(batch));
      stopping = true;
   }
   work_ready.notify_one();
   worker.join();
   ZSTD_freeCCtx(ctx);
}

void compressor::add(prepared_block& target, std::vector<char>&& raw) {
   add({&target, std::move(raw)});
}

void compressor::add(prepared_block& target, signed_block_ptr block, const block_id_type& id,
                     std::optional<cached_trace>&& onblock, std::map<transaction_id_type, cached_trace>&& traces) {
   add({&target, {}, std::move(block), id, std::move(onblock), std::move(traces)});
}

void compressor::add(job&& j) {
   try {
      if (added_count - finished.load() >= max_pending) {
         submit();
         std::unique_lock g(mutex);
         work_done.wait(g, [&] { return added_count - finished.load() < max_pending; });
      }
      added.push_back(j.target);
      batch.push_back(std::move(j));
      ++added_count;
      if (batch.size() >= batch_size)
         submit();
   } catch (...) {
      std::lock_guard g(mutex);
      if (!error)
         error = std::current_exception();
      throw;
   }
}

void compressor::submit() {
   if (batch.empty())
      return;
   std::deque<std::vector<job>> done;
   {
      std::lock_guard g(mutex);
      queue.push_back(std::move(batch));
      done.swap(returned);
   }
   batch = {};
   work_ready.notify_one();
   batch.reserve(batch_size);
}

std::vector<prepared_block*> compressor::wait() {
   try {
      submit();
   } catch (...) {
      std::lock_guard g(mutex);
      if (!error)
         error = std::current_exception();
   }
   std::exception_ptr           failure;
   std::deque<std::vector<job>> done;
   {
      std::unique_lock g(mutex);
      work_done.wait(g, [&] { return queue.empty() && !busy; });
      failure = error;
      done.swap(returned);
   }
   if (failure) {
      try {
         std::rethrow_exception(failure);
      } catch (const fc::exception& e) {
         throw compression_exception(e.to_detail_string());
      } catch (const std::exception& e) {
         throw compression_exception(e.what());
      } catch (...) {
         throw compression_exception("unknown block build or compression failure");
      }
   }
   std::vector<prepared_block*> targets;
   targets.swap(added);
   return targets;
}

build_counts compressor::take_built() {
   std::lock_guard g(mutex);
   return std::exchange(built, {});
}

void compressor::run() {
   std::unique_lock g(mutex);
   for (;;) {
      work_ready.wait(g, [&] { return stopping || !queue.empty(); });
      if (queue.empty())
         return;
      auto jobs = std::move(queue.front());
      queue.pop_front();
      busy = true;
      const bool skip = bool(error);
      g.unlock();
      std::exception_ptr failure;
      build_counts       counts;
      if (!skip) {
         try {
            for (auto& j : jobs) {
               if (j.block) {
                  fault_point("replay_block_build", j.target->block_num);
                  auto b = build_block(*j.block, j.id, j.onblock, j.traces);
                  j.target->glob_min     = b.glob_min;
                  j.target->glob_max     = b.glob_max;
                  j.target->action_count = b.action_count;
                  j.target->raw_size     = b.blob.size();
                  j.target->abis         = std::move(b.abis);
                  j.raw                  = std::move(b.blob);
                  counts.add({1, j.target->action_count, j.target->raw_size, j.target->glob_max});
               }
               std::vector<char> c(ZSTD_compressBound(j.raw.size()));
               size_t n = ZSTD_compressCCtx(ctx, c.data(), c.size(), j.raw.data(), j.raw.size(), ZSTD_LEVEL);
               if (ZSTD_isError(n))
                  throw compression_exception(std::string("zstd compression failed: ") + ZSTD_getErrorName(n));
               c.resize(n);
               j.target->compressed = std::move(c);
            }
         } catch (...) {
            failure = std::current_exception();
         }
      }
      for (auto& j : jobs)
         j.raw = {};
      const auto count = jobs.size();
      g.lock();
      returned.push_back(std::move(jobs));
      if (failure && !error)
         error = failure;
      built.add(counts);
      finished += count;
      busy = false;
      work_done.notify_all();
   }
}

} // namespace eosio::roborovski_writer
