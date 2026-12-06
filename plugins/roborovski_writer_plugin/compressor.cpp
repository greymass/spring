#include <eosio/roborovski_writer_plugin/compressor.hpp>

namespace eosio::roborovski_writer {

compressor::compressor(size_t batch_size)
   : batch_size(batch_size) {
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
   batch.push_back({&target, std::move(raw)});
   added.push_back(&target);
   if (batch.size() >= batch_size)
      submit();
}

void compressor::submit() {
   if (batch.empty())
      return;
   {
      std::lock_guard g(mutex);
      queue.push_back(std::move(batch));
   }
   batch = {};
   batch.reserve(batch_size);
   work_ready.notify_one();
}

std::vector<prepared_block*> compressor::wait() {
   submit();
   std::string failure;
   {
      std::unique_lock g(mutex);
      work_done.wait(g, [&] { return queue.empty() && !busy; });
      failure.swap(error);
   }
   std::vector<prepared_block*> done;
   done.swap(added);
   if (!failure.empty())
      throw compression_exception(failure);
   return done;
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
      const bool skip = !error.empty();
      g.unlock();
      std::string failure;
      if (!skip) {
         try {
            for (auto& j : jobs) {
               std::vector<char> c(ZSTD_compressBound(j.raw.size()));
               size_t n = ZSTD_compressCCtx(ctx, c.data(), c.size(), j.raw.data(), j.raw.size(), ZSTD_LEVEL);
               if (ZSTD_isError(n)) {
                  failure = std::string("zstd compression failed: ") + ZSTD_getErrorName(n);
                  break;
               }
               c.resize(n);
               j.target->compressed = std::move(c);
            }
         } catch (const std::exception& e) {
            failure = e.what();
         }
      }
      jobs.clear();
      g.lock();
      if (!failure.empty() && error.empty())
         error = failure;
      busy = false;
      if (queue.empty())
         work_done.notify_all();
   }
}

} // namespace eosio::roborovski_writer
