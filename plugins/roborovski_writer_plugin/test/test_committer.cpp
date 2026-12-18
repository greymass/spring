#include <boost/test/unit_test.hpp>

#include <eosio/roborovski_writer_plugin/committer.hpp>
#include <eosio/roborovski_writer_plugin/types.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

using namespace eosio::roborovski_writer;

BOOST_AUTO_TEST_SUITE(committer_tests)

BOOST_AUTO_TEST_CASE(runs_each_task_on_another_thread) {
   committer       c;
   std::thread::id ran_on;
   int             runs = 0;
   for (int i = 0; i < 3; ++i) {
      c.start([&] {
         ran_on = std::this_thread::get_id();
         ++runs;
      });
      BOOST_TEST(c.started());
      c.wait();
      BOOST_TEST(!c.started());
   }
   BOOST_TEST(runs == 3);
   BOOST_TEST((ran_on != std::this_thread::get_id()));
}

BOOST_AUTO_TEST_CASE(wait_and_done_without_a_task) {
   committer c;
   BOOST_TEST(c.done());
   c.wait();
}

BOOST_AUTO_TEST_CASE(done_reports_a_running_task) {
   committer          c;
   std::promise<void> release;
   auto               gate = release.get_future();
   c.start([&] { gate.wait(); });
   BOOST_TEST(!c.done());
   release.set_value();
   c.wait();
   BOOST_TEST(c.done());
}

BOOST_AUTO_TEST_CASE(a_second_start_before_wait_is_refused) {
   committer c;
   c.start([] {});
   BOOST_CHECK_THROW(c.start([] {}), writer_exception);
   c.wait();
}

BOOST_AUTO_TEST_CASE(wait_rethrows_the_task_failure_once) {
   committer c;
   c.start([] { throw io_exception("disk gone"); });
   BOOST_CHECK_EXCEPTION(c.wait(), io_exception,
                         [](const io_exception& e) { return std::string(e.what()) == "disk gone"; });
   c.wait();
   bool ran = false;
   c.start([&] { ran = true; });
   c.wait();
   BOOST_TEST(ran);
}

BOOST_AUTO_TEST_CASE(destructor_finishes_the_task_in_flight) {
   std::atomic<bool> finished = false;
   {
      committer c;
      c.start([&] {
         std::this_thread::sleep_for(std::chrono::milliseconds(50));
         finished = true;
      });
   }
   BOOST_TEST(finished.load());
}

BOOST_AUTO_TEST_SUITE_END()
