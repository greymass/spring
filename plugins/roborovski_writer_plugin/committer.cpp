#include <eosio/roborovski_writer_plugin/committer.hpp>
#include <eosio/roborovski_writer_plugin/types.hpp>

namespace eosio::roborovski_writer {

committer::committer() { worker = std::thread([this] { run(); }); }

committer::~committer() {
   {
      std::lock_guard g(mutex);
      stopping = true;
   }
   work_ready.notify_one();
   worker.join();
}

void committer::start(std::function<void()> t) {
   if (in_flight)
      throw writer_exception("a commit is already in flight");
   {
      std::lock_guard g(mutex);
      task     = std::move(t);
      queued   = true;
      finished = false;
      failure  = nullptr;
   }
   in_flight = true;
   work_ready.notify_one();
}

bool committer::done() {
   if (!in_flight)
      return true;
   std::lock_guard g(mutex);
   return finished;
}

void committer::wait() {
   if (!in_flight)
      return;
   std::exception_ptr f;
   {
      std::unique_lock g(mutex);
      work_done.wait(g, [&] { return finished; });
      f = std::exchange(failure, nullptr);
   }
   in_flight = false;
   if (f)
      std::rethrow_exception(f);
}

void committer::run() {
   std::unique_lock g(mutex);
   for (;;) {
      work_ready.wait(g, [&] { return stopping || queued; });
      if (!queued)
         return;
      queued = false;
      auto t = std::move(task);
      task   = nullptr;
      g.unlock();
      std::exception_ptr f;
      try {
         t();
      } catch (...) {
         f = std::current_exception();
      }
      g.lock();
      failure  = f;
      finished = true;
      work_done.notify_all();
   }
}

} // namespace eosio::roborovski_writer
