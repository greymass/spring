#include <boost/test/unit_test.hpp>

#include <eosio/roborovski_writer_plugin/compressor.hpp>

#include <list>
#include <random>

using namespace eosio::roborovski_writer;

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

BOOST_AUTO_TEST_SUITE_END()
