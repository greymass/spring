#pragma once
#include <eosio/roborovski_writer_plugin/buffer_log.hpp>
#include <eosio/roborovski_writer_plugin/progress.hpp>

#include <zstd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace eosio::roborovski_writer {

// Each target must stay alive and its worker-written fields unread until wait() returns.
class compressor {
public:
   struct job {
      prepared_block*                            target = nullptr;
      std::vector<char>                          raw;
      signed_block_ptr                           block;
      block_id_type                              id;
      std::optional<cached_trace>                 onblock;
      std::map<transaction_id_type, cached_trace> traces;
   };

   explicit compressor(size_t batch_size = 32, size_t max_pending = 64);
   ~compressor();
   compressor(const compressor&)            = delete;
   compressor& operator=(const compressor&) = delete;

   void add(prepared_block& target, std::vector<char>&& raw);
   void add(prepared_block& target, signed_block_ptr block, const block_id_type& id,
            std::optional<cached_trace>&& onblock, std::map<transaction_id_type, cached_trace>&& traces);

   // Returns the targets added since the last wait, all compressed; throws compression_exception if any failed.
   std::vector<prepared_block*> wait();

   // Counts of the blocks built since the last call; safe while the worker runs.
   build_counts take_built();

private:
   void add(job&& j);
   void submit();
   void run();

   size_t                       batch_size;
   size_t                       max_pending;
   size_t                       added_count = 0;
   std::vector<job>             batch;
   std::vector<prepared_block*> added;

   std::mutex                    mutex;
   std::condition_variable       work_ready;
   std::condition_variable       work_done;
   std::deque<std::vector<job>>  queue;
   // Finished jobs come back so the adding thread frees the traces it allocated.
   std::deque<std::vector<job>>  returned;
   std::atomic<size_t>           finished = 0;
   bool                          busy     = false;
   bool                          stopping = false;
   std::exception_ptr            error;
   build_counts                  built;
   ZSTD_CCtx*                    ctx = nullptr;
   std::thread                   worker;
};

} // namespace eosio::roborovski_writer
