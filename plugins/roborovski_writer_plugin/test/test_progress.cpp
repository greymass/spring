#include <boost/test/unit_test.hpp>

#include <fstream>
#include <unistd.h>

#include <eosio/roborovski_writer_plugin/progress.hpp>

using namespace eosio::roborovski_writer;

BOOST_AUTO_TEST_SUITE(progress_tests)

BOOST_AUTO_TEST_CASE(matches_coreindex_sync_line) {
   progress_sample s;
   s.block        = 25000000;
   s.committed    = 24995000;
   s.target       = 50000000;
   s.elapsed_s    = 3.0;
   s.writer_s     = 0.412;
   s.commit_s     = 0.0874;
   s.applied      = 9000;
   s.transactions = 13500;
   s.built        = {9000, 18000, 9000ull * 2048, 123456789};
   BOOST_TEST(format_progress(s) == "Block: 25000000 / 50000000 (50.0%)\t3000 BPS | 17.6 MB (2048 B/blk) | "
                                    "2.0 acts/blk, 1.5 txns/blk | glob: 123456789 | writer: 412 of 3000 ms | commit: 87 ms | "
                                    "committed: 24995000");
}

BOOST_AUTO_TEST_CASE(unknown_target_and_idle_interval) {
   progress_sample s;
   s.block     = 7;
   s.committed = 7;
   s.elapsed_s = 3.0;
   BOOST_TEST(format_progress(s) == "Block: 7 / ?\t0 BPS | 0 B (0 B/blk) | 0.0 acts/blk, 0.0 txns/blk | glob: 0 | "
                                    "writer: 0 of 3000 ms | commit: 0 ms | committed: 7");
}

BOOST_AUTO_TEST_CASE(intervals_between_commits_show_the_blocks_processed) {
   progress_meter meter;
   uint32_t       block = 219169950;
   for (int interval = 0; interval < 3; ++interval) {
      for (int i = 0; i < 850; ++i)
         meter.applied(++block, 115);
      meter.built({832, 832 * 304, 832 * 46184ull, 71439002624ull + block});
      auto s      = meter.take();
      s.committed = 219169950;
      s.target    = 473000000;
      s.elapsed_s = 10;
      BOOST_TEST(format_progress(s) ==
                 "Block: " + std::to_string(block) + " / 473000000 (46.3%)\t85 BPS | 36.6 MB (46184 B/blk) | "
                 "304.0 acts/blk, 115.0 txns/blk | glob: " + std::to_string(71439002624ull + block) +
                 " | writer: 0 of 10000 ms | commit: 0 ms | committed: 219169950");
   }
   const auto idle = meter.take();
   BOOST_TEST(idle.block == block);
   BOOST_TEST(idle.applied == 0u);
   BOOST_TEST(idle.built.blocks == 0u);
   BOOST_TEST(idle.built.glob == 71439002624ull + block);
}

BOOST_AUTO_TEST_CASE(interval_waits_for_the_first_built_block) {
   progress_meter meter;
   BOOST_TEST(!meter.awaiting_build());
   meter.stored(1);
   BOOST_TEST(!meter.awaiting_build());
   meter.applied(2, 1);
   BOOST_TEST(meter.awaiting_build());
   meter.built({});
   BOOST_TEST(meter.awaiting_build());
   meter.built({1, 1, 100, 1});
   BOOST_TEST(!meter.awaiting_build());
   meter.take();
   BOOST_TEST(!meter.awaiting_build());
}

BOOST_AUTO_TEST_CASE(blocks_the_store_holds_show_position_and_rate) {
   progress_meter meter;
   for (uint32_t n = 1001; n <= 1770; ++n)
      meter.stored(n);
   auto s      = meter.take();
   s.committed = 5000;
   s.target    = 10000;
   s.elapsed_s = 10;
   BOOST_TEST(format_progress(s) == "Block: 1770 / 10000 (17.7%)\t77 BPS | already stored | writer: 0 of 10000 ms | "
                                    "commit: 0 ms | committed: 5000");
}

BOOST_AUTO_TEST_CASE(interval_that_passes_the_stored_head_averages_new_blocks_only) {
   progress_meter meter;
   for (uint32_t n = 1; n <= 60; ++n)
      meter.stored(n);
   for (uint32_t n = 61; n <= 100; ++n)
      meter.applied(n, 3);
   meter.built({32, 64, 32 * 100, 9});
   auto s      = meter.take();
   s.committed = 60;
   s.elapsed_s = 1;
   BOOST_TEST(format_progress(s) == "Block: 100 / ?\t100 BPS | 3.1 KB (100 B/blk) | 2.0 acts/blk, 3.0 txns/blk | "
                                    "glob: 9 | writer: 0 of 1000 ms | commit: 0 ms | committed: 60");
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
