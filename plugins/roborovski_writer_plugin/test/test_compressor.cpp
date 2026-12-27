#include <boost/test/unit_test.hpp>

#include <eosio/roborovski_writer_plugin/block_builder.hpp>
#include <eosio/roborovski_writer_plugin/compressor.hpp>
#include <eosio/roborovski_writer_plugin/fault.hpp>

#include <fc/bitutil.hpp>

#include <future>
#include <mutex>
#include <thread>

#include <list>
#include <limits>
#include <random>

using namespace eosio::roborovski_writer;
using namespace eosio::chain;

namespace {

std::vector<char> sample_blob(uint32_t seed, size_t size) {
   std::mt19937      rng(seed);
   std::vector<char> b(size);
   for (size_t i = 0; i < size; ++i)
      b[i] = static_cast<char>(i % 7 == 0 ? rng() : i % 13);
   return b;
}

std::vector<char> inline_compress(const std::vector<char>& raw) {
   ZSTD_CCtx*        ctx = ZSTD_createCCtx();
   std::vector<char> c(ZSTD_compressBound(raw.size()));
   c.resize(ZSTD_compressCCtx(ctx, c.data(), c.size(), raw.data(), raw.size(), ZSTD_LEVEL));
   ZSTD_freeCCtx(ctx);
   return c;
}

struct fixture_block {
   signed_block_ptr                            block;
   block_id_type                               id;
   std::optional<cached_trace>                  onblock;
   std::map<transaction_id_type, cached_trace> traces;
};

cached_trace fixture_trace(uint32_t seed, bool setabi = false) {
   signed_transaction trx;
   trx.expiration = fc::time_point_sec(1000 + seed);
   trx.signatures.emplace_back();
   auto packed = std::make_shared<packed_transaction>(std::move(trx), packed_transaction::compression_type::none);
   auto trace  = std::make_shared<transaction_trace>();
   trace->id   = packed->id();
   trace->receipt = transaction_receipt_header(transaction_receipt_header::executed);
   trace->receipt->cpu_usage_us = seed;
   action_trace at;
   at.receiver       = name("eosio");
   at.act.account    = at.receiver;
   at.act.name       = name(setabi ? "setabi" : "onblock");
   at.action_ordinal = 1;
   at.elapsed        = fc::microseconds(42);
   at.receipt.emplace();
   at.receipt->receiver        = at.receiver;
   at.receipt->global_sequence = seed * 10;
   at.act.data = {1, 2, 3};
   if (setabi) {
      const std::string abi("\x0e" "eosio::abi/1.0" "\0\0\0\0\0\0\0", 22);
      const auto account = name("alice").to_uint64_t();
      at.act.data.clear();
      for (int i = 0; i < 8; ++i)
         at.act.data.push_back(static_cast<char>(account >> (8 * i)));
      at.act.data.push_back(static_cast<char>(abi.size()));
      at.act.data.insert(at.act.data.end(), abi.begin(), abi.end());
   }
   trace->action_traces.push_back(at);
   at.context_free = true;
   trace->action_traces.push_back(at);
   return {trace, packed};
}

fixture_block fixture(uint32_t seed) {
   auto block = std::make_shared<signed_block>();
   block->previous._hash[0] = fc::endian_reverse_u32(seed + 1);
   block->timestamp = block_timestamp_type(1000 + seed);
   fixture_block f;
   f.id.data()[5] = static_cast<char>(seed);
   if (seed % 4) {
      f.onblock = fixture_trace(seed + 1);
      auto ct = fixture_trace(seed + 100, seed % 4 == 3);
      if (seed % 4 == 2) {
         ct.trace->failed_dtrx_trace = std::make_shared<transaction_trace>();
         ct.trace->failed_dtrx_trace->id.data()[0] = static_cast<char>(seed);
      }
      const auto id = ct.trace->failed_dtrx_trace ? ct.trace->failed_dtrx_trace->id : ct.trace->id;
      block->transactions.emplace_back(id);
      f.traces.emplace(id, std::move(ct));
   }
   f.block = std::move(block);
   return f;
}

void enqueue(compressor& c, prepared_block& target, fixture_block&& f) {
   target.block_num = f.block->block_num();
   target.id       = f.id;
   target.parent   = f.block->previous;
   c.add(target, std::move(f.block), f.id, std::move(f.onblock), std::move(f.traces));
}

struct observer_guard {
   explicit observer_guard(std::function<void(const char*, uint32_t)> f) { set_fault_observer(std::move(f)); }
   ~observer_guard() { set_fault_observer({}); }
};

} // namespace

BOOST_AUTO_TEST_SUITE(compressor_tests)

BOOST_AUTO_TEST_CASE(matches_inline_compression) {
   compressor                c(4);
   std::list<prepared_block> blocks;
   std::vector<std::vector<char>> raws;
   for (uint32_t i = 0; i < 37; ++i) {
      raws.push_back(sample_blob(i, 64 + i * 97));
      auto& b     = blocks.emplace_back();
      b.block_num = i + 2;
      b.raw_size  = raws.back().size();
      c.add(b, std::vector<char>(raws.back()));
   }
   auto done = c.wait();
   BOOST_TEST(done.size() == 37u);
   size_t i = 0;
   for (const auto& b : blocks) {
      BOOST_TEST(done[i] == &b);
      BOOST_TEST((b.compressed == inline_compress(raws[i])));
      ++i;
   }
   BOOST_TEST(c.wait().empty());
}

BOOST_AUTO_TEST_CASE(wait_after_each_partial_batch) {
   compressor                c(32);
   std::list<prepared_block> blocks;
   for (uint32_t round = 0; round < 5; ++round) {
      for (uint32_t i = 0; i < 3; ++i) {
         auto& b = blocks.emplace_back();
         c.add(b, sample_blob(round * 10 + i, 300));
      }
      auto done = c.wait();
      BOOST_TEST(done.size() == 3u);
      for (auto* p : done)
         BOOST_TEST(!p->compressed.empty());
   }
}

BOOST_AUTO_TEST_CASE(destructor_finishes_queued_work) {
   std::list<prepared_block> blocks;
   {
      compressor c(2);
      for (uint32_t i = 0; i < 9; ++i)
         c.add(blocks.emplace_back(), sample_blob(i, 500));
   }
   for (const auto& b : blocks)
      BOOST_TEST(!b.compressed.empty());
}

BOOST_AUTO_TEST_CASE(worker_build_matches_inline) {
   std::list<prepared_block> blocks;
   std::vector<built_block> expected;
   compressor c(4, 8);
   for (uint32_t i = 0; i < 37; ++i) {
      auto f = fixture(i);
      expected.push_back(build_block(*f.block, f.id, f.onblock, f.traces));
      enqueue(c, blocks.emplace_back(), std::move(f));
   }
   auto done = c.wait();
   BOOST_REQUIRE_EQUAL(done.size(), expected.size());
   size_t i = 0;
   for (const auto& b : blocks) {
      const auto& want = expected[i++];
      BOOST_TEST(b.block_num == want.block_num);
      BOOST_TEST(b.id == want.id);
      BOOST_TEST(b.parent == fixture(i - 1).block->previous);
      BOOST_TEST(b.glob_min == want.glob_min);
      BOOST_TEST(b.glob_max == want.glob_max);
      BOOST_TEST(b.action_count == want.action_count);
      BOOST_TEST(b.raw_size == want.blob.size());
      BOOST_TEST((b.compressed == inline_compress(want.blob)));
      BOOST_REQUIRE_EQUAL(b.abis.size(), want.abis.size());
      for (size_t j = 0; j < b.abis.size(); ++j) {
         BOOST_TEST(b.abis[j].block_num == want.abis[j].block_num);
         BOOST_TEST(b.abis[j].contract == want.abis[j].contract);
         BOOST_TEST(b.abis[j].json == want.abis[j].json);
      }
   }
   BOOST_TEST(c.wait().empty());
}

BOOST_AUTO_TEST_CASE(built_counts_arrive_before_wait_and_reset) {
   std::list<prepared_block> blocks;
   compressor   c(4, 8);
   build_counts seen, expected;
   for (uint32_t i = 0; i < 40; ++i) {
      auto f = fixture(i);
      const auto b = build_block(*f.block, f.id, f.onblock, f.traces);
      expected.add({1, b.action_count, b.blob.size(), b.glob_max});
      enqueue(c, blocks.emplace_back(), std::move(f));
   }
   seen.add(c.take_built());
   BOOST_TEST(seen.blocks >= 32u);
   c.wait();
   seen.add(c.take_built());
   BOOST_TEST(seen.blocks == 40u);
   BOOST_TEST(seen.actions == expected.actions);
   BOOST_TEST(seen.bytes == expected.bytes);
   BOOST_TEST(seen.glob == expected.glob);
   BOOST_TEST(c.take_built().blocks == 0u);
}

BOOST_AUTO_TEST_CASE(traces_released_on_adding_thread) {
   std::list<prepared_block> blocks;
   std::vector<std::thread::id> freed_on;
   std::mutex               freed_mutex;
   compressor c(4, 8);
   for (uint32_t i = 1; i < 20; ++i) {
      if (i % 4 == 0)
         continue;
      auto f = fixture(i);
      f.onblock->trace = std::shared_ptr<transaction_trace>(
          new transaction_trace(*f.onblock->trace), [&](transaction_trace* p) {
             std::lock_guard g(freed_mutex);
             freed_on.push_back(std::this_thread::get_id());
             delete p;
          });
      enqueue(c, blocks.emplace_back(), std::move(f));
   }
   c.wait();
   std::lock_guard g(freed_mutex);
   BOOST_TEST(freed_on.size() == 15u);
   for (const auto& id : freed_on)
      BOOST_TEST((id == std::this_thread::get_id()));
}

BOOST_AUTO_TEST_CASE(build_failure_surfaces_at_wait) {
   prepared_block target;
   compressor c;
   auto f = fixture(1);
   f.onblock->trace->action_traces[0].receipt->receiver = name("wrong");
   enqueue(c, target, std::move(f));
   BOOST_CHECK_EXCEPTION(c.wait(), compression_exception, [](const compression_exception& e) {
      return std::string(e.what()).find("differs from receipt receiver") != std::string::npos;
   });
   BOOST_CHECK_THROW(c.wait(), compression_exception);
}

BOOST_AUTO_TEST_CASE(submission_failure_stays_failed) {
   prepared_block target;
   compressor c(std::numeric_limits<size_t>::max(), std::numeric_limits<size_t>::max());
   c.add(target, sample_blob(1, 64));
   BOOST_CHECK_THROW(c.wait(), compression_exception);
   BOOST_CHECK_THROW(c.wait(), compression_exception);
}

BOOST_AUTO_TEST_CASE(worker_build_fault_surfaces_at_wait) {
   auto spec = parse_fault_spec("replay_block_build:fail:42");
   BOOST_REQUIRE(spec);
   BOOST_TEST(spec->fail);
   BOOST_TEST(spec->min_block == 42u);
   std::thread::id worker;
   observer_guard observer([&](const char* point, uint32_t) {
      if (std::string(point) == "replay_block_build") {
         worker = std::this_thread::get_id();
         throw io_exception("worker build fault");
      }
   });
   prepared_block target;
   compressor c;
   enqueue(c, target, fixture(1));
   BOOST_CHECK_EXCEPTION(c.wait(), compression_exception, [](const compression_exception& e) {
      return std::string(e.what()) == "worker build fault";
   });
   BOOST_TEST((worker != std::this_thread::get_id()));
}

BOOST_AUTO_TEST_CASE(queue_bound_waits_for_the_worker) {
   for (auto [batch_size, limit] : {std::pair{32u, 1u}, {32u, 2u}, {32u, 5u}, {2u, 3u}}) {
      std::promise<void> entered, release, adding;
      auto gate = release.get_future();
      auto started = entered.get_future();
      auto attempting = adding.get_future();
      observer_guard observer([&](const char* point, uint32_t block) {
         if (std::string(point) == "replay_block_build" && block == 2) {
            entered.set_value();
            gate.wait();
         }
      });
      std::vector<prepared_block> blocks(limit + 1);
      compressor c(batch_size, limit);
      for (size_t i = 0; i < limit; ++i)
         enqueue(c, blocks[i], fixture(i));
      auto producer = std::async(std::launch::async, [&] {
         adding.set_value();
         enqueue(c, blocks.back(), fixture(limit));
      });
      attempting.wait();
      const auto running = started.wait_for(std::chrono::seconds(5));
      const auto blocked = producer.wait_for(std::chrono::milliseconds(50));
      release.set_value();
      producer.get();
      BOOST_TEST((running == std::future_status::ready));
      BOOST_TEST((blocked == std::future_status::timeout));
      BOOST_TEST(c.wait().size() == limit + 1);
      for (const auto& b : blocks)
         BOOST_TEST(!b.compressed.empty());
   }
}

BOOST_AUTO_TEST_CASE(destructor_builds_queued_blocks) {
   std::list<prepared_block> blocks;
   std::vector<std::vector<char>> expected;
   {
      compressor c(4, 8);
      for (uint32_t i = 0; i < 9; ++i) {
         auto f = fixture(i);
         expected.push_back(inline_compress(build_block(*f.block, f.id, f.onblock, f.traces).blob));
         enqueue(c, blocks.emplace_back(), std::move(f));
      }
   }
   size_t i = 0;
   for (const auto& b : blocks)
      BOOST_TEST((b.compressed == expected[i++]));
}

BOOST_AUTO_TEST_SUITE_END()
