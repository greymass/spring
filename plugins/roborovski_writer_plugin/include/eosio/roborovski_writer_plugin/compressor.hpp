#pragma once
#include <eosio/roborovski_writer_plugin/buffer_log.hpp>

#include <zstd.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace eosio::roborovski_writer {

// Each target must stay alive and its compressed bytes unread until wait() returns.
class compressor {
public:
   struct job {
      prepared_block*   target = nullptr;
      std::vector<char> raw;
   };

   explicit compressor(size_t batch_size = 32);
   ~compressor();
   compressor(const compressor&)            = delete;
   compressor& operator=(const compressor&) = delete;

   void add(prepared_block& target, std::vector<char>&& raw);

   // Returns the targets added since the last wait, all compressed; throws compression_exception if any failed.
   std::vector<prepared_block*> wait();

private:
   void submit();
   void run();

   size_t                       batch_size;
   std::vector<job>             batch;
   std::vector<prepared_block*> added;

   std::mutex                    mutex;
   std::condition_variable       work_ready;
   std::condition_variable       work_done;
   std::deque<std::vector<job>>  queue;
   bool                          busy     = false;
   bool                          stopping = false;
   std::string                   error;
   ZSTD_CCtx*                    ctx = nullptr;
   std::thread                   worker;
};

} // namespace eosio::roborovski_writer
