#include <boost/test/unit_test.hpp>

#include <fstream>
#include <unistd.h>

#include <eosio/roborovski_writer_plugin/progress.hpp>

using namespace eosio::roborovski_writer;

BOOST_AUTO_TEST_SUITE(progress_tests)

BOOST_AUTO_TEST_CASE(matches_coreindex_sync_line) {
   progress_sample s;
   s.committed    = 25000000;
   s.target       = 50000000;
   s.elapsed_s    = 3.0;
   s.writer_s     = 0.412;
   s.commit_s     = 0.0874;
   s.blocks       = 9000;
   s.actions      = 18000;
   s.transactions = 13500;
   s.bytes        = 9000ull * 2048;
   s.glob         = 123456789;
   BOOST_TEST(format_progress(s) == "Block: 25000000 / 50000000 (50.0%)\t3000 BPS | 17.6 MB (2048 B/blk) | "
                                    "2.0 acts/blk, 1.5 txns/blk | glob: 123456789 | writer: 412 of 3000 ms | commit: 87 ms");
}

BOOST_AUTO_TEST_CASE(unknown_target_and_idle_interval) {
   progress_sample s;
   s.committed = 7;
   s.elapsed_s = 3.0;
   BOOST_TEST(format_progress(s) == "Block: 7 / ?\t0 BPS | 0 B (0 B/blk) | 0.0 acts/blk, 0.0 txns/blk | glob: 0 | "
                                    "writer: 0 of 3000 ms | commit: 0 ms");
}

BOOST_AUTO_TEST_CASE(block_log_end_without_a_log) {
   BOOST_TEST(block_log_end("/nonexistent/blocks") == 0u);
}

BOOST_AUTO_TEST_CASE(slow_cpu_governors_reads_each_cpu) {
   const auto dir = std::filesystem::temp_directory_path() / ("rw-governors-" + std::to_string(::getpid()));
   std::filesystem::remove_all(dir);
   auto governor = [&](const std::string& cpu, const std::string& g) {
      std::filesystem::create_directories(dir / cpu / "cpufreq");
      std::ofstream(dir / cpu / "cpufreq" / "scaling_governor") << g << "\n";
   };
   BOOST_TEST(slow_cpu_governors(dir).empty());
   governor("cpu0", "performance");
   governor("cpu1", "performance");
   std::filesystem::create_directories(dir / "cpufreq");
   std::filesystem::create_directories(dir / "cpuidle");
   BOOST_TEST(slow_cpu_governors(dir).empty());
   governor("cpu12", "schedutil");
   governor("cpu13", "powersave");
   BOOST_TEST((slow_cpu_governors(dir) == std::set<std::string>{"powersave", "schedutil"}));
   std::filesystem::remove_all(dir);
   BOOST_TEST(slow_cpu_governors("/nonexistent/cpu").empty());
}

BOOST_AUTO_TEST_CASE(warn_pending_live_from_threshold_then_every_quarter) {
   BOOST_TEST(!warn_pending(PENDING_WARN_HEIGHTS - 1, 0, true));
   BOOST_TEST(warn_pending(PENDING_WARN_HEIGHTS, 0, true));
   BOOST_TEST(!warn_pending(PENDING_WARN_HEIGHTS + PENDING_WARN_HEIGHTS / 4 - 1, PENDING_WARN_HEIGHTS, true));
   BOOST_TEST(warn_pending(PENDING_WARN_HEIGHTS + PENDING_WARN_HEIGHTS / 4, PENDING_WARN_HEIGHTS, true));
}

BOOST_AUTO_TEST_CASE(warn_pending_never_during_replay) {
   BOOST_TEST(!warn_pending(PENDING_WARN_HEIGHTS, 0, false));
   BOOST_TEST(!warn_pending(9000, 0, false));
   BOOST_TEST(!warn_pending(1000000, PENDING_WARN_HEIGHTS, false));
}

BOOST_AUTO_TEST_SUITE_END()
