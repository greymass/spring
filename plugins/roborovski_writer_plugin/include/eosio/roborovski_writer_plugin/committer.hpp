#pragma once
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace eosio::roborovski_writer {

// Runs one task at a time on its own thread; the caller waits for each task before starting the next.
class committer {
public:
   committer();
   ~committer();
   committer(const committer&)            = delete;
   committer& operator=(const committer&) = delete;

   void start(std::function<void()> task);
   bool started() const { return in_flight; }
   bool done();
   // Blocks until the started task finishes and rethrows anything it threw.
   void wait();

private:
   void run();

   bool in_flight = false;

   std::mutex              mutex;
   std::condition_variable work_ready;
   std::condition_variable work_done;
   std::function<void()>   task;
   bool                    queued   = false;
   bool                    finished = false;
   bool                    stopping = false;
   std::exception_ptr      failure;
   std::thread             worker;
};

} // namespace eosio::roborovski_writer
