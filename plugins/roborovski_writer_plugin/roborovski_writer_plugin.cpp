#include <eosio/roborovski_writer_plugin/abi_json.hpp>
#include <eosio/roborovski_writer_plugin/block_builder.hpp>
#include <eosio/roborovski_writer_plugin/buffer_log.hpp>
#include <eosio/roborovski_writer_plugin/committer.hpp>
#include <eosio/roborovski_writer_plugin/compressor.hpp>
#include <eosio/roborovski_writer_plugin/fault.hpp>
#include <eosio/roborovski_writer_plugin/progress.hpp>
#include <eosio/roborovski_writer_plugin/roborovski_writer_plugin.hpp>
#include <eosio/roborovski_writer_plugin/store.hpp>

#include <eosio/chain/account_object.hpp>
#include <eosio/chain/exceptions.hpp>
#include <eosio/resource_monitor_plugin/resource_monitor_plugin.hpp>

#include <boost/signals2/connection.hpp>
#include <fc/io/raw.hpp>
#include <fc/log/logger.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

#include <sys/stat.h>

namespace eosio {
using namespace chain;
using namespace roborovski_writer;
using boost::signals2::scoped_connection;

static auto _roborovski_writer_plugin = application::register_plugin<roborovski_writer_plugin>();

const std::string logger_name("roborovski_writer");
fc::logger        _roborovski_writer_log;

const std::string logger_perf_name("roborovski_writer_perf");
fc::logger        _roborovski_writer_perf_log;

constexpr uint32_t REPLAY_COMMIT_BLOCKS   = 10000;
constexpr uint32_t REPLAY_HEADROOM_BLOCKS = 1000;
constexpr size_t   RECENT_RING_SIZE     = 1000;
constexpr uint64_t MIB                  = 1024ull * 1024ull;

namespace {

int64_t now_us() {
   return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
       .count();
}

hash_bytes to_hash(const fc::sha256& id) {
   hash_bytes h;
   std::memcpy(h.data(), id.data(), 32);
   return h;
}

std::string block_range(uint32_t from, uint32_t to) {
   return from == to ? std::to_string(from) : std::to_string(from) + " to " + std::to_string(to);
}

} // namespace

struct writer_metrics {
   std::atomic<uint32_t> notified_block{0};
   std::atomic<uint32_t> prepared_block{0};
   std::atomic<uint32_t> committed_block{0};
   std::atomic<double>   notify_to_commit_seconds{0};
   std::atomic<double>   fsync_seconds{0};
   std::atomic<uint64_t> failures_total{0};
   std::atomic<uint64_t> pending_blocks{0};
   std::atomic<uint64_t> pending_bytes{0};
   std::atomic<uint64_t> free_core{0};
   std::atomic<uint64_t> free_abi{0};
   std::atomic<uint64_t> free_buffer{0};

   struct recent_entry {
      uint32_t block        = 0;
      int64_t  notified_us  = 0;
      int64_t  committed_us = 0;
   };
   std::mutex               recent_mutex;
   std::deque<recent_entry> recent;

   std::string prometheus_text() {
      std::string out;
      auto metric = [&](const char* name, const char* type, const std::string& value) {
         out += std::string("# TYPE roborovski_writer_") + name + " " + type + "\n";
         out += std::string("roborovski_writer_") + name + " " + value + "\n";
      };
      metric("notified_block", "gauge", std::to_string(notified_block.load()));
      metric("prepared_block", "gauge", std::to_string(prepared_block.load()));
      metric("committed_block", "gauge", std::to_string(committed_block.load()));
      metric("notify_to_commit_seconds", "gauge", std::to_string(notify_to_commit_seconds.load()));
      metric("fsync_seconds", "gauge", std::to_string(fsync_seconds.load()));
      metric("failures_total", "counter", std::to_string(failures_total.load()));
      metric("pending_blocks", "gauge", std::to_string(pending_blocks.load()));
      metric("pending_bytes", "gauge", std::to_string(pending_bytes.load()));
      out += "# TYPE roborovski_writer_disk_free_bytes gauge\n";
      out += "roborovski_writer_disk_free_bytes{filesystem=\"core\"} " + std::to_string(free_core.load()) + "\n";
      out += "roborovski_writer_disk_free_bytes{filesystem=\"abi\"} " + std::to_string(free_abi.load()) + "\n";
      out += "roborovski_writer_disk_free_bytes{filesystem=\"buffer\"} " + std::to_string(free_buffer.load()) + "\n";
      return out;
   }

   fc::variant recent_json() {
      std::lock_guard g(recent_mutex);
      fc::variants    rows;
      rows.reserve(recent.size());
      for (const auto& r : recent)
         rows.emplace_back(fc::mutable_variant_object()("block", r.block)("notified_at_us", r.notified_us)(
             "committed_at_us", r.committed_us));
      return fc::variant(rows);
   }
};

struct roborovski_writer_plugin_impl {
   chain_plugin*         chain_plug = nullptr;
   std::filesystem::path core_dir;
   std::filesystem::path abi_dir;
   std::filesystem::path buffer_dir;
   uint64_t              headroom_bytes     = 0;
   uint32_t              unchecked_blocks   = 0;
   uint32_t              unsafe_block       = 0;
   uint32_t              unsafe_held_block  = 0;
   bool                  compression_failed = false;
   uint64_t              buffer_limit_bytes = 0;
   uint32_t              log_interval_s     = 0;
   uint32_t              replay_target      = 0;

   std::optional<scoped_connection> applied_transaction_connection;
   std::optional<scoped_connection> block_start_connection;
   std::optional<scoped_connection> accepted_block_connection;
   std::optional<scoped_connection> irreversible_block_connection;

   std::map<transaction_id_type, cached_trace> cached_traces;
   std::optional<cached_trace>                 onblock_trace;

   std::unique_ptr<roborovski_writer::store> out;
   std::unique_ptr<writer_lock>              buffer_lock;
   std::unique_ptr<buffer_log>               buffer;
   std::multimap<uint32_t, prepared_block>   held;
   uint64_t                                  held_bytes = 0;
   uint64_t                                  held_placeholder_bytes = 0;
   ZSTD_CCtx*                                zstd_ctx   = nullptr;
   std::unique_ptr<compressor>               replay_compressor;
   std::unique_ptr<committer>                commit_thread;
   std::optional<publish_job>                in_flight;
   std::vector<std::pair<uint32_t, block_id_type>> unpublished;
   uint32_t                                  published_head = 0;
   hash_bytes                                published_head_id{};

   bool     live           = false;
   bool     failed         = false;
   bool     caught_up      = false;
   bool     needs_seed     = false;
   bool     initialized    = false;
   bool     stopped        = false;
   uint32_t first_block    = 0;
   uint32_t since_commit   = 0;
   size_t   warned_pending = 0;

   std::map<uint32_t, int64_t> notified_at;
   writer_metrics              metrics;

   struct perf_counts {
      uint64_t blocks       = 0;
      uint64_t actions      = 0;
      uint64_t transactions = 0;
      uint64_t bytes        = 0;
      uint64_t glob         = 0;
   };
   perf_counts                           perf_published;
   perf_counts                           perf_committed;
   perf_counts                           in_flight_counts;
   std::chrono::steady_clock::duration   perf_writer_time{};
   std::chrono::steady_clock::duration   perf_commit_time{};
   std::chrono::steady_clock::time_point perf_start;

   ~roborovski_writer_plugin_impl() {
      // A replay stopped before plugin_startup never reaches plugin_shutdown.
      stop();
      commit_thread.reset();
      replay_compressor.reset();
      if (zstd_ctx)
         ZSTD_freeCCtx(zstd_ctx);
   }

   void plugin_initialize(const variables_map& options);
   void plugin_startup();
   void plugin_shutdown();
   void stop();
   void register_http();

   void on_applied_transaction(const transaction_trace_ptr& trace, const packed_transaction_ptr& ptrx);
   void on_block_start(uint32_t block_num);
   void on_accepted_block(const signed_block_ptr& block, const block_id_type& id);
   void on_irreversible_block(const signed_block_ptr& block, const block_id_type& id);

   void     catch_up();
   void     seed_abi_cache();
   void     publish(uint32_t block_num, const block_id_type& id);
   const prepared_block& resolve_publish(uint32_t block_num, const block_id_type& id,
                                         std::deque<prepared_block>& buffered);
   void     track_published(const prepared_block& block);
   void     verify_committed(uint32_t block_num, const block_id_type& id);
   void     commit();
   void     start_commit();
   void     reap(bool block);
   void     settle();
   void     adopt_commit(const commit_job& job, const perf_counts& counts);
   void     check_headroom();
   void     check_buffer_limit(uint64_t extra = 0) const;
   std::filesystem::path replay_abort_path() const { return buffer_dir / "replay-abort"; }
   void     record_replay_abort(const std::string& reason);
   void     clear_replay_abort(const variables_map& options);
   void     spill();
   void     finish_compression();
   void     publish_unpublished();
   uint32_t queued_head() const { return unpublished.empty() ? published_head : unpublished.back().first; }
   uint64_t pending_bytes() const { return buffer->disk_bytes() + held_bytes; }
   void     update_first_block();
   uint32_t committed_head() const { return out->committed().head; }
      void     log_progress();

   template <typename F>
   void guarded(const char* where, F&& f);
};

template <typename F>
void roborovski_writer_plugin_impl::guarded(const char* where, F&& f) {
   if (failed)
      EOS_THROW(chain::controller_emit_signal_exception, "Roborovski writer stopped after an earlier failure");
   std::string reason;
   const auto  started = std::chrono::steady_clock::now();
   try {
      f();
      perf_writer_time += std::chrono::steady_clock::now() - started;
      return;
   } catch (const fc::exception& e) {
      reason = e.to_detail_string();
   } catch (const std::exception& e) {
      reason = e.what();
   }
   failed = true;
   metrics.failures_total++;
   fc_elog(_roborovski_writer_log, "Roborovski writer failed in ${w}: ${e}", ("w", where)("e", reason));
   record_replay_abort(reason);
   try {
      spill();
   } catch (const std::exception& e) {
      record_replay_abort(e.what());
      fc_elog(_roborovski_writer_log, "Roborovski writer failed to buffer its held blocks: ${e}", ("e", e.what()));
   }
   app().quit();
   EOS_THROW(chain::controller_emit_signal_exception, "Roborovski writer cannot continue: ${e}", ("e", reason));
}

void roborovski_writer_plugin_impl::plugin_initialize(const variables_map& options) {
   chain_plug = app().find_plugin<chain_plugin>();
   EOS_ASSERT(chain_plug, chain::missing_chain_plugin_exception, "chain_plugin required");
   auto& chain = chain_plug->chain();

   auto resolve = [](std::filesystem::path p) { return p.is_relative() ? app().data_dir() / p : p; };
   core_dir     = resolve(options.at("roborovski-writer-dir").as<std::filesystem::path>());
   abi_dir      = options.count("roborovski-writer-abi-dir")
                      ? resolve(options.at("roborovski-writer-abi-dir").as<std::filesystem::path>())
                      : core_dir / "abis";
   buffer_dir   = options.count("roborovski-writer-buffer-dir")
                      ? resolve(options.at("roborovski-writer-buffer-dir").as<std::filesystem::path>())
                      : core_dir / "buffer";
   headroom_bytes     = options.at("roborovski-writer-headroom-mb").as<uint64_t>() * MIB;
   buffer_limit_bytes = options.at("roborovski-writer-buffer-limit-mb").as<uint64_t>() * MIB;
   log_interval_s     = options.at("roborovski-writer-log-interval").as<uint32_t>();
   if (log_interval_s > 0)
      replay_target = block_log_end(options.count("blocks-dir")
                                        ? resolve(options.at("blocks-dir").as<std::filesystem::path>())
                                        : app().data_dir() / "blocks");

   try {
      configure_fault_hook(std::getenv("ROBOROVSKI_WRITER_FAULT"), _roborovski_writer_log);
      out = std::make_unique<roborovski_writer::store>(core_dir, abi_dir, to_hash(chain.get_chain_id()),
                                                       _roborovski_writer_log);
      published_head    = out->written_head();
      published_head_id = out->written_head_id();
      buffer_lock = std::make_unique<writer_lock>(buffer_dir);
      buffer      = std::make_unique<buffer_log>(buffer_dir, out->core_binding().core_uuid, out->committed().epoch);
      buffer->discard_through(committed_head());
      clear_replay_abort(options);
      check_headroom();
   } catch (const fc::exception&) {
      throw;
   } catch (const std::exception& e) {
      EOS_THROW(chain::plugin_config_exception, "Roborovski writer cannot open its storage: ${e}", ("e", e.what()));
   }

   zstd_ctx = ZSTD_createCCtx();
   EOS_ASSERT(zstd_ctx, chain::plugin_config_exception, "Roborovski writer cannot create a zstd context");
   replay_compressor = std::make_unique<compressor>();
   commit_thread     = std::make_unique<committer>();

   const auto& scan = buffer->scan_report();
   fc_ilog(_roborovski_writer_log,
           "Roborovski writer core storage: ${c}, ABI cache: ${a}, buffer: ${b}, committed block: ${h}, "
           "buffered entries: ${e}, buffer bytes truncated: ${t}",
           ("c", core_dir.string())("a", abi_dir.string())("b", buffer_dir.string())("h", committed_head())(
               "e", scan.entries)("t", scan.bytes_truncated));

   const auto& m = out->committed();
   needs_seed    = m.head == 0 && m.abi_index_len == 0 && m.abi_floor == 0;
   update_first_block();
   metrics.committed_block = committed_head();

   if (auto resmon = app().find_plugin<resource_monitor_plugin>()) {
      auto device = [](const std::filesystem::path& p) -> std::optional<dev_t> {
         struct stat st{};
         if (::stat(p.c_str(), &st) != 0)
            return std::nullopt;
         return st.st_dev;
      };
      resmon->monitor_directory(abi_dir);
      resmon->monitor_directory(buffer_dir);
      // The resource monitor logs and stats every slice directory under a registered path.
      const auto core_device = device(core_dir);
      if (!core_device || (core_device != device(abi_dir) && core_device != device(buffer_dir)))
         resmon->monitor_directory(core_dir);
   }

   perf_start = std::chrono::steady_clock::now();

   applied_transaction_connection.emplace(chain.applied_transaction().connect(
       [this](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> t) {
          const auto started = std::chrono::steady_clock::now();
          on_applied_transaction(std::get<0>(t), std::get<1>(t));
          perf_writer_time += std::chrono::steady_clock::now() - started;
       }));
   block_start_connection.emplace(chain.block_start().connect([this](uint32_t block_num) {
      guarded("block start", [&] { on_block_start(block_num); });
   }));
   accepted_block_connection.emplace(chain.accepted_block().connect([this](const block_signal_params& t) {
      const auto& [block, id] = t;
      // A revision below the block means nodeos opened no undo session for it, so a failure cannot roll it back.
      const auto revision = chain_plug->chain().db().revision();
      unsafe_block        = revision < static_cast<int64_t>(block->block_num()) ? block->block_num() : 0;
      guarded("accepted block", [&] { on_accepted_block(block, id); });
      unsafe_block = 0;
   }));
   irreversible_block_connection.emplace(chain.irreversible_block().connect([this](const block_signal_params& t) {
      const auto& [block, id] = t;
      guarded("irreversible block", [&] { on_irreversible_block(block, id); });
   }));

   if (const auto slow = slow_cpu_governors("/sys/devices/system/cpu"); !slow.empty()) {
      std::string names;
      for (const auto& g : slow)
         names += (names.empty() ? "" : ", ") + g;
      fc_wlog(_roborovski_writer_log,
              "CPU frequency governor ${g} is in use; nodeos replays and applies blocks markedly slower than under "
              "performance, which the plugin's README recommends",
              ("g", names));
   }

   register_http();
   initialized = true;
}

void roborovski_writer_plugin_impl::register_http() {
   auto& http = app().get_plugin<http_plugin>();
   http.add_async_handler({"/v1/roborovski_writer/metrics", api_category::prometheus,
                           [this](std::string&&, std::string&&, url_response_callback&& cb) {
                              cb(200, fc::variant(metrics.prometheus_text()));
                           }},
                          http_content_type::plaintext);
   http.add_async_handler({"/v1/roborovski_writer/recent", api_category::chain_ro,
                           [this](std::string&&, std::string&&, url_response_callback&& cb) {
                              cb(200, metrics.recent_json());
                           }});
}

void roborovski_writer_plugin_impl::plugin_startup() {
   if (failed)
      return;
   try {
      catch_up();
      commit();
      spill();
   } catch (const std::exception& e) {
      failed = true;
      metrics.failures_total++;
      record_replay_abort(e.what());
      fc_elog(_roborovski_writer_log, "Roborovski writer failed at startup: ${e}", ("e", e.what()));
      try {
         spill();
      } catch (const std::exception& se) {
         record_replay_abort(se.what());
         fc_elog(_roborovski_writer_log, "Roborovski writer failed to buffer its held blocks: ${e}", ("e", se.what()));
      }
      throw;
   }
   live = true;
   fc_ilog(_roborovski_writer_log, "Roborovski writer started live at committed block ${b}", ("b", committed_head()));
}

void roborovski_writer_plugin_impl::plugin_shutdown() { stop(); }

void roborovski_writer_plugin_impl::stop() {
   if (stopped)
      return;
   stopped = true;
   applied_transaction_connection.reset();
   block_start_connection.reset();
   accepted_block_connection.reset();
   irreversible_block_connection.reset();
   if (!initialized)
      return;
   try {
      if (!failed)
         commit();
   } catch (const std::exception& e) {
      record_replay_abort(e.what());
      fc_elog(_roborovski_writer_log, "Roborovski writer failed its shutdown commit: ${e}", ("e", e.what()));
   }
   try {
      spill();
      fc_ilog(_roborovski_writer_log, "Roborovski writer stopped at committed block ${b}", ("b", committed_head()));
   } catch (const std::exception& e) {
      record_replay_abort(e.what());
      fc_elog(_roborovski_writer_log, "Roborovski writer failed to buffer its held blocks: ${e}", ("e", e.what()));
   }
   settle();
   try {
      out->close();
   } catch (const std::exception& e) {
      fc_elog(_roborovski_writer_log, "Roborovski writer failed to close its storage: ${e}", ("e", e.what()));
   }
}

void roborovski_writer_plugin_impl::update_first_block() {
   const auto& m = out->committed();
   first_block   = m.head > 0 ? 0 : std::max<uint32_t>(m.abi_floor, 1) + 1;
}

void roborovski_writer_plugin_impl::check_headroom() {
   unchecked_blocks = 0;
   auto check = [&](const std::filesystem::path& dir, std::atomic<uint64_t>& gauge, const char* name) {
      const uint64_t free = free_bytes(dir);
      gauge               = free;
      if (free < headroom_bytes)
         throw io_exception(std::string("the ") + name + " filesystem at " + dir.string() + " has " +
                            std::to_string(free / MIB) + " MiB free, below the " +
                            std::to_string(headroom_bytes / MIB) + " MiB reserve");
   };
   check(core_dir, metrics.free_core, "core storage");
   check(abi_dir, metrics.free_abi, "ABI cache");
   check(buffer_dir, metrics.free_buffer, "buffer");
}

void roborovski_writer_plugin_impl::record_replay_abort(const std::string& reason) {
   const uint32_t block = unsafe_block ? unsafe_block : compression_failed ? unsafe_held_block : 0;
   if (!block)
      return;
   try {
      const std::string note = "block " + std::to_string(block) + ": " + reason;
      write_file_atomic_durable(replay_abort_path(), std::vector<char>(note.begin(), note.end()));
      fc_elog(_roborovski_writer_log,
              "nodeos applied block ${b} without an undo session, so its state changes stay in chain state; nodeos "
              "will not start with the writer until chain state is rebuilt",
              ("b", block));
   } catch (const std::exception& e) {
      fc_elog(_roborovski_writer_log, "Roborovski writer failed to record the replay abort: ${e}", ("e", e.what()));
   }
}

void roborovski_writer_plugin_impl::clear_replay_abort(const variables_map& options) {
   const auto path = replay_abort_path();
   if (!std::filesystem::exists(path))
      return;
   const auto        bytes = read_file(path);
   const std::string note(bytes.begin(), bytes.end());
   const bool rebuilt = options.at("replay-blockchain").as<bool>() || options.at("hard-replay-blockchain").as<bool>() ||
                        options.at("delete-all-blocks").as<bool>() || options.count("snapshot");
   EOS_ASSERT(rebuilt, chain::plugin_config_exception,
              "Roborovski writer failed during a replay in a block nodeos applied without an undo session (${n}); "
              "chain state keeps that block's changes and starting again would apply it twice. Rebuild chain state "
              "by starting nodeos with --replay-blockchain, --hard-replay-blockchain or --snapshot at or below "
              "committed block ${h}, and the plugin removes ${p}",
              ("n", note)("h", committed_head())("p", path.string()));
   std::filesystem::remove(path);
   sync_dir(buffer_dir);
   fc_ilog(_roborovski_writer_log, "nodeos is rebuilding chain state; removed ${p} (${n})", ("p", path.string())("n", note));
}

void roborovski_writer_plugin_impl::finish_compression() {
   std::vector<prepared_block*> done;
   try {
      done = replay_compressor->wait();
   } catch (const compression_exception&) {
      compression_failed = true;
      throw;
   }
   held_bytes -= std::exchange(held_placeholder_bytes, 0);
   for (auto* p : done)
      held_bytes += p->compressed.size();
}

void roborovski_writer_plugin_impl::check_buffer_limit(uint64_t extra) const {
   if (pending_bytes() + extra > buffer_limit_bytes)
      throw io_exception("the buffer holds " + std::to_string(pending_bytes() / MIB) +
                         " MiB awaiting irreversibility, above the " + std::to_string(buffer_limit_bytes / MIB) +
                         " MiB bound; nodeos has not advanced finality past block " + std::to_string(committed_head()));
}

void roborovski_writer_plugin_impl::publish_unpublished() {
   reap(true);
   if (unpublished.empty())
      return;
   finish_compression();
   check_buffer_limit();
   auto queued = std::move(unpublished);
   unpublished.clear();
   for (const auto& [num, id] : queued)
      publish(num, id);
}

void roborovski_writer_plugin_impl::spill() {
   settle();
   unpublished.clear();
   finish_compression();
   if (held.empty())
      return;
   const size_t n = held.size();
   for (const auto& [num, p] : held)
      buffer->append(p, true);
   held.clear();
   held_bytes = 0;
   unsafe_held_block = 0;
   fc_ilog(_roborovski_writer_log, "Buffered ${n} held blocks above committed block ${b}", ("n", n)("b", committed_head()));
}

void roborovski_writer_plugin_impl::catch_up() {
   if (caught_up)
      return;
   reap(true);
   caught_up = true;
   if (needs_seed)
      return;

   auto&          chain = chain_plug->chain();
   const uint32_t root  = chain.fork_db_has_root() ? chain.fork_db_root().block_num() : chain.head().block_num();
   const uint32_t from  = std::max(committed_head() + 1, first_block);
   if (root < from)
      return;
   fc_ilog(_roborovski_writer_log, "Nodeos is irreversible through block ${r}; publishing blocks ${f} from the buffer",
           ("r", root)("f", block_range(from, root)));
   for (uint32_t n = from; n <= root; ++n) {
      auto id = chain.chain_block_id_for_num(n);
      if (!id)
         throw data_corruption_exception("nodeos is irreversible through block " + std::to_string(root) +
                                         " but cannot name block " + std::to_string(n) +
                                         "; restore from a snapshot at or below block " +
                                         std::to_string(committed_head()) + " and replay");
      publish(n, *id);
      if (log_interval_s > 0)
         if (auto b = chain.fetch_block_by_number(n))
            perf_published.transactions += stored_transaction_count(*b);
   }
   commit();
}

void roborovski_writer_plugin_impl::on_applied_transaction(const transaction_trace_ptr&  trace,
                                                           const packed_transaction_ptr& ptrx) {
   if (!trace->receipt)
      return;
   if (trace->receipt->status != transaction_receipt_header::executed &&
       trace->receipt->status != transaction_receipt_header::soft_fail)
      return;
   if (is_onblock(*trace))
      onblock_trace.emplace(cached_trace{trace, ptrx});
   else if (trace->failed_dtrx_trace)
      cached_traces[trace->failed_dtrx_trace->id] = {trace, ptrx};
   else
      cached_traces[trace->id] = {trace, ptrx};
}

void roborovski_writer_plugin_impl::on_block_start(uint32_t block_num) {
   catch_up();
   if (!live) {
      fault_point("replay_block_started", block_num);
      if (++unchecked_blocks >= REPLAY_HEADROOM_BLOCKS)
         check_headroom();
   }
   if (needs_seed)
      seed_abi_cache();
   cached_traces.clear();
   onblock_trace.reset();
}

void roborovski_writer_plugin_impl::seed_abi_cache() {
   reap(true);
   needs_seed           = false;
   auto&          chain = chain_plug->chain();
   const uint32_t head  = chain.head().block_num();
   const auto&    idx   = chain.db().get_index<account_index, by_name>();
   auto&          abis  = out->abis();
   size_t         count = 0;
   for (const auto& account : idx) {
      if (account.abi.size() == 0)
         continue;
      auto json = abi_binary_to_json(account.abi.data(), account.abi.size());
      if (!json) {
         fc_wlog(_roborovski_writer_log, "ABI of ${a} at block ${b} cannot be decoded and is not seeded",
                 ("a", account.name)("b", head));
         continue;
      }
      abis.write({head, account.name.to_uint64_t(), std::move(*json)});
      ++count;
   }
   out->set_abi_floor(head > 1 ? head : 0);
   fault_point("abi_initialized", head);
   check_headroom();
   out->commit();
   update_first_block();
   fc_ilog(_roborovski_writer_log,
           "Seeded the ABI cache with ${n} contract ABIs at block ${b}; history starts at block ${f}",
           ("n", count)("b", head)("f", first_block));
}

void roborovski_writer_plugin_impl::on_accepted_block(const signed_block_ptr& block, const block_id_type& id) {
   catch_up();
   const uint32_t block_num = block->block_num();
   if (block_num <= queued_head() || block_num < first_block || needs_seed) {
      cached_traces.clear();
      onblock_trace.reset();
      return;
   }

   if (!live)
      fault_point("replay_block_accepted", block_num);
   prepared_block p;
   p.block_num = block_num;
   p.id        = id;
   p.parent    = block->previous;
   if (live) {
      auto built = build_block(*block, id, onblock_trace, cached_traces);
      cached_traces.clear();
      onblock_trace.reset();
      p.glob_min     = built.glob_min;
      p.glob_max     = built.glob_max;
      p.action_count = built.action_count;
      p.raw_size     = built.blob.size();
      p.abis         = std::move(built.abis);
      std::vector<char> c(ZSTD_compressBound(built.blob.size()));
      size_t n = ZSTD_compressCCtx(zstd_ctx, c.data(), c.size(), built.blob.data(), built.blob.size(), ZSTD_LEVEL);
      if (ZSTD_isError(n))
         throw compression_exception(std::string("zstd compression failed: ") + ZSTD_getErrorName(n));
      c.resize(n);
      p.compressed = std::move(c);
   }

   if (live)
      check_headroom();
   const uint64_t size = live ? p.compressed.size() : fc::raw::pack_size(*block);
   check_buffer_limit(size);
   if (live) {
      buffer->append(p, true);
      fault_point("buffer_synced", block_num);
   } else {
      auto it = held.emplace(block_num, std::move(p));
      held_bytes += size;
      held_placeholder_bytes += size;
      unsafe_held_block = std::max(unsafe_held_block, unsafe_block);
      replay_compressor->add(it->second, block, id, std::move(onblock_trace), std::move(cached_traces));
   }

   metrics.prepared_block = block_num;
   metrics.pending_bytes  = pending_bytes();
   const size_t pending   = block_num > committed_head() ? block_num - committed_head() : 0;
   metrics.pending_blocks = pending;
   if (warn_pending(pending, warned_pending, live)) {
      warned_pending = pending;
      fc_wlog(_roborovski_writer_log, "${n} blocks await irreversibility above committed block ${h}",
              ("n", pending)("h", committed_head()));
   } else if (pending < PENDING_WARN_HEIGHTS) {
      warned_pending = 0;
   }
}

void roborovski_writer_plugin_impl::on_irreversible_block(const signed_block_ptr& block, const block_id_type& id) {
   catch_up();
   reap(false);
   const uint32_t block_num = block->block_num();
   metrics.notified_block   = block_num;

   if (block_num < first_block)
      return;
   if (block_num <= queued_head()) {
      publish_unpublished();
      verify_committed(block_num, id);
      return;
   }
   notified_at[block_num] = now_us();
   if (live)
      publish(block_num, id);
   else
      unpublished.emplace_back(block_num, id);
   if (log_interval_s > 0)
      perf_published.transactions += stored_transaction_count(*block);
   if (live)
      commit();
   else if (++since_commit >= REPLAY_COMMIT_BLOCKS)
      start_commit();
   if (log_interval_s > 0 && std::chrono::steady_clock::now() - perf_start >= std::chrono::seconds(log_interval_s))
      log_progress();
}

void roborovski_writer_plugin_impl::verify_committed(uint32_t block_num, const block_id_type& id) {
   if (block_num > committed_head())
      reap(true);
   const auto want = to_hash(id);
   hash_bytes have;
   if (block_num == published_head)
      have = published_head_id;
   else if (block_num <= committed_head())
      have = read_stored_block_id(core_dir, block_num);
   else
      throw data_corruption_exception("irreversible block " + std::to_string(block_num) +
                                      " arrived again below the written head " + std::to_string(published_head) +
                                      " before it was committed");
   if (have != want)
      throw data_corruption_exception("block " + std::to_string(block_num) + " is " + id.str() +
                                      " in nodeos but " + hex(have.data(), 32) +
                                      " in committed history; stop and repair core storage");
}

const prepared_block& roborovski_writer_plugin_impl::resolve_publish(uint32_t block_num, const block_id_type& id,
                                                                    std::deque<prepared_block>& buffered) {
   const uint32_t head = published_head;
   if (head > 0 && block_num > head + 1)
      throw data_corruption_exception("core storage ends at block " + std::to_string(head) +
                                      " but nodeos made block " + std::to_string(block_num) +
                                      " irreversible; blocks " + block_range(head + 1, block_num - 1) +
                                      " are missing, restore from a snapshot at or below block " +
                                      std::to_string(head));
   if (head == 0 && block_num > first_block)
      throw data_corruption_exception("history starts at block " + std::to_string(first_block) +
                                      " but nodeos made block " + std::to_string(block_num) +
                                      " irreversible; blocks " + block_range(first_block, block_num - 1) +
                                      " are missing, restore from the snapshot the ABI cache was seeded from");
   const prepared_block* block = nullptr;
   auto [lo, hi] = held.equal_range(block_num);
   for (auto it = lo; it != hi; ++it)
      if (it->second.id == id)
         block = &it->second;
   if (!block) {
      auto ref = buffer->find(block_num, id);
      if (!ref)
         throw data_corruption_exception("irreversible block " + std::to_string(block_num) + " " + id.str() +
                                         " is in neither committed storage nor the buffer; restore from a snapshot "
                                         "at or below block " + std::to_string(committed_head()) + " and replay");
      buffered.push_back(buffer->read(block_num, *ref));
      block = &buffered.back();
   }
   return *block;
}

void roborovski_writer_plugin_impl::publish(uint32_t block_num, const block_id_type& id) {
   reap(true);
   std::deque<prepared_block> buffered;
   const auto& block = resolve_publish(block_num, id, buffered);
   if (published_head > 0 && to_hash(block.parent) != published_head_id)
      throw data_corruption_exception("buffered block " + std::to_string(block_num) +
                                      " does not descend from block " + std::to_string(published_head) + " " +
                                      hex(published_head_id.data(), 32));
   out->append(block);
   track_published(block);
}

void roborovski_writer_plugin_impl::track_published(const prepared_block& block) {
   published_head    = block.block_num;
   published_head_id = to_hash(block.id);
   perf_published.blocks += 1;
   perf_published.actions += block.action_count;
   perf_published.bytes += block.raw_size;
   perf_published.glob = std::max(perf_published.glob, block.glob_max);
}

void roborovski_writer_plugin_impl::commit() {
   reap(true);
   publish_unpublished();
   finish_compression();
   if (!held.empty())
      check_buffer_limit();
   check_headroom();
   const auto committing = std::chrono::steady_clock::now();
   auto       job        = out->stage_commit();
   out->run_commit(job);
   perf_commit_time += std::chrono::steady_clock::now() - committing;
   perf_counts counts;
   if (job.changed) {
      counts       = std::exchange(perf_published, {.glob = perf_published.glob});
      since_commit = 0;
   }
   adopt_commit(job, counts);
}

void roborovski_writer_plugin_impl::start_commit() {
   reap(true);
   finish_compression();
   check_buffer_limit();
   check_headroom();
   const auto staging = std::chrono::steady_clock::now();
   auto& job = in_flight.emplace();
   job.blocks.reserve(unpublished.size());
   for (const auto& [num, id] : unpublished) {
      const auto& block = resolve_publish(num, id, job.buffered);
      job.blocks.push_back(&block);
      track_published(block);
   }
   unpublished.clear();
   in_flight_counts   = std::exchange(perf_published, {.glob = perf_published.glob});
   since_commit       = 0;
   commit_thread->start([this] { in_flight->run(*out); });
   perf_commit_time += std::chrono::steady_clock::now() - staging;
}

void roborovski_writer_plugin_impl::reap(bool block) {
   if (!in_flight || (!block && !commit_thread->done()))
      return;
   const auto waiting = std::chrono::steady_clock::now();
   try {
      commit_thread->wait();
   } catch (...) {
      in_flight.reset();
      throw;
   }
   perf_commit_time += std::chrono::steady_clock::now() - waiting;
   const auto job = std::move(in_flight->commit);
   in_flight.reset();
   adopt_commit(job, in_flight_counts);
}

void roborovski_writer_plugin_impl::settle() {
   try {
      reap(true);
   } catch (const std::exception& e) {
      fc_elog(_roborovski_writer_log, "Roborovski writer's commit in flight failed: ${e}", ("e", e.what()));
   }
}

void roborovski_writer_plugin_impl::adopt_commit(const commit_job& job, const perf_counts& counts) {
   const uint32_t before = committed_head();
   if (!out->finish_commit(job))
      return;
   perf_committed.blocks += counts.blocks;
   perf_committed.actions += counts.actions;
   perf_committed.transactions += counts.transactions;
   perf_committed.bytes += counts.bytes;
   perf_committed.glob = std::max(perf_committed.glob, counts.glob);
   const auto&   m         = out->committed();
   const int64_t done      = now_us();
   metrics.committed_block = m.head;
   metrics.fsync_seconds   = out->last_fsync_seconds();
   if (auto it = notified_at.find(m.head); it != notified_at.end())
      metrics.notify_to_commit_seconds = static_cast<double>(done - it->second) / 1e6;
   {
      std::lock_guard g(metrics.recent_mutex);
      for (auto it = notified_at.upper_bound(before); it != notified_at.end() && it->first <= m.head; ++it) {
         metrics.recent.push_back({it->first, it->second, done});
         if (metrics.recent.size() > RECENT_RING_SIZE)
            metrics.recent.pop_front();
      }
   }
   notified_at.erase(notified_at.begin(), notified_at.upper_bound(m.head));

   // Blocks through this head finished compression before the commit was staged.
   for (auto it = held.begin(); it != held.end() && it->first <= m.head; it = held.erase(it))
      held_bytes -= it->second.compressed.size();
   if (unsafe_held_block <= m.head)
      unsafe_held_block = 0;
   if (buffer->discard_through(m.head) > 0)
      fault_point("segment_reclaimed", m.head);
   const uint32_t highest = std::max(buffer->highest(), held.empty() ? 0u : held.rbegin()->first);
   metrics.pending_bytes  = pending_bytes();
   metrics.pending_blocks = highest > m.head ? highest - m.head : 0;
}

void roborovski_writer_plugin_impl::log_progress() {
   const auto   now  = std::chrono::steady_clock::now();
   const auto   head = committed_head();
   const double secs = std::chrono::duration<double>(now - perf_start).count();
   progress_sample s;
   s.committed    = head;
   s.target       = std::max(live ? metrics.notified_block.load() : replay_target, head);
   s.elapsed_s    = secs;
   s.writer_s     = std::chrono::duration<double>(perf_writer_time).count();
   s.commit_s     = std::chrono::duration<double>(perf_commit_time).count();
   s.blocks       = perf_committed.blocks;
   s.actions      = perf_committed.actions;
   s.transactions = perf_committed.transactions;
   s.bytes        = perf_committed.bytes;
   s.glob         = perf_committed.glob;
   fc_ilog(_roborovski_writer_perf_log, "${line}", ("line", format_progress(s)));
   perf_committed   = {.glob = perf_committed.glob};
   perf_writer_time = {};
   perf_commit_time = {};
   perf_start       = now;
}

roborovski_writer_plugin::roborovski_writer_plugin()
   : my(new roborovski_writer_plugin_impl()) {}

roborovski_writer_plugin::~roborovski_writer_plugin() = default;

void roborovski_writer_plugin::set_program_options(options_description& cli, options_description& cfg) {
   auto options = cfg.add_options();
   options("roborovski-writer-dir", bpo::value<std::filesystem::path>()->default_value("roborovski"),
           "the location of Roborovski core storage (absolute path or relative to application data dir)");
   options("roborovski-writer-abi-dir", bpo::value<std::filesystem::path>(),
           "the location of the Roborovski ABI cache (absolute path or relative to application data dir); "
           "defaults to the abis directory inside core storage");
   options("roborovski-writer-buffer-dir", bpo::value<std::filesystem::path>(),
           "the location of the buffer that holds accepted blocks until they are irreversible and committed "
           "(absolute path or relative to application data dir); defaults to the buffer directory inside core storage");
   options("roborovski-writer-headroom-mb", bpo::value<uint64_t>()->default_value(4096),
           "free space in MiB that must remain on each filesystem the writer uses; nodeos stops below it");
   options("roborovski-writer-buffer-limit-mb", bpo::value<uint64_t>()->default_value(16384),
           "the most buffered output in MiB awaiting irreversibility; nodeos stops above it");
   options("roborovski-writer-log-interval", bpo::value<uint32_t>()->default_value(0),
           "seconds between ingestion rate lines on the roborovski_writer_perf logger, in coreindex's sync line "
           "format; 0 turns them off");
}

void roborovski_writer_plugin::plugin_initialize(const variables_map& options) {
   handle_sighup();
   my->plugin_initialize(options);
}

void roborovski_writer_plugin::plugin_startup() { my->plugin_startup(); }

void roborovski_writer_plugin::plugin_shutdown() { my->plugin_shutdown(); }

void roborovski_writer_plugin::handle_sighup() {
   fc::logger::update(logger_name, _roborovski_writer_log);
   fc::logger::update(logger_perf_name, _roborovski_writer_perf_log);
}

} // namespace eosio
