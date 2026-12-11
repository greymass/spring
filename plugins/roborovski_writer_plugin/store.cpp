#include <eosio/roborovski_writer_plugin/fault.hpp>
#include <eosio/roborovski_writer_plugin/store.hpp>

#include <chrono>
#include <cstring>

namespace eosio::roborovski_writer {

store::store(const std::filesystem::path& core_dir, const std::filesystem::path& abi_dir, const hash_bytes& chain_id,
             fc::logger& l)
   : log(l) {
   create_directories_durable(core_dir);
   create_directories_durable(abi_dir);
   core_root = std::filesystem::canonical(core_dir);
   abi_root  = std::filesystem::canonical(abi_dir);
   if (core_root == abi_root)
      throw layout_exception("core storage and the ABI cache need separate directories (both are " +
                             core_root.string() + ")");

   core_lock = std::make_unique<writer_lock>(core_root);
   abi_lock  = std::make_unique<writer_lock>(abi_root);

   load(chain_id);
   if (have_manifest)
      recover();
   else
      adopt();
   if (bindings_unsaved) {
      write_bindings("chain_id_core_written");
      fc_ilog(log, "Recorded chain ID ${c} in the store binding", ("c", hex(core_bind.chain_id.data(), 32)));
   }
   pending_floor = current.abi_floor;

   core = std::make_unique<slice_writer>(core_root, log);
   core->on_rotate = [](uint32_t slice_num) { fault_point("slice_rotated", slice_start(slice_num)); };
   abi  = std::make_unique<abi_writer>(abi_root);

   const auto& tail = core->bounds();
   if (tail.head != current.head || tail.slice_data_end != current.slice_data_end ||
       tail.slice_index_len != current.slice_index_len)
      throw data_corruption_exception("core storage ends at block " + std::to_string(tail.head) +
                                      " after recovery, but the manifest commits block " +
                                      std::to_string(current.head));
   const auto abi_extent = abi->sync();
   if (abi_extent.data_end != current.abi_data_end || abi_extent.index_len != current.abi_index_len)
      throw data_corruption_exception("the ABI cache does not match its committed extent after recovery");
   sync_dir(abi_root);
   std::memcpy(head_id.data(), current.head_id.data(), 32);
   staged = current;
   write_file_replace(published_path(core_root), current.serialize());
}

void store::load(const hash_bytes& chain_id) {
   remove_stray_temps(core_root / CONTROL_DIR_NAME, MANIFEST_NAME);
   remove_stray_temps(core_root / CONTROL_DIR_NAME, PUBLISHED_NAME);
   remove_stray_temps(core_root, BINDING_NAME);
   remove_stray_temps(abi_root, BINDING_NAME);
   remove_stray_temps(abi_root, "abis.index");

   auto m    = manifest::read(core_root);
   auto pair = resolve_binding_pair(binding::read(core_root), binding::read(abi_root), m.has_value());
   const auto& core_b = pair.core;

   if (core_b) {
      if (core_b->slice_span != BLOCKS_PER_SLICE)
         throw binding_exception("store is bound to " + std::to_string(core_b->slice_span) +
                                 "-block slices; the writer requires " + std::to_string(BLOCKS_PER_SLICE));
      if (chain_id != hash_bytes{} && core_b->chain_known() && core_b->chain_id != chain_id)
         throw binding_exception("store is bound to chain " + hex(core_b->chain_id.data(), 32) +
                                 ", nodeos serves chain " + hex(chain_id.data(), 32));
      core_bind        = *core_b;
      abi_bind         = *pair.abi;
      bindings_unsaved = pair.rewrite;
   } else {
      core_bind.role       = binding_role::core;
      core_bind.chain_id   = chain_id;
      core_bind.core_uuid  = new_uuid();
      core_bind.abi_uuid   = new_uuid();
      core_bind.slice_span = BLOCKS_PER_SLICE;
      abi_bind             = core_bind;
      abi_bind.role        = binding_role::abi;
   }
   if (m) {
      if (m->core_uuid != core_bind.core_uuid || m->abi_uuid != core_bind.abi_uuid)
         throw binding_exception("manifest names store " + format_uuid(m->core_uuid) + "/" + format_uuid(m->abi_uuid) +
                                 ", binding names " + format_uuid(core_bind.core_uuid) + "/" +
                                 format_uuid(core_bind.abi_uuid));
      current       = *m;
      have_manifest = true;
   }
   if (core_b && chain_id != hash_bytes{} && !core_bind.chain_known()) {
      core_bind.chain_id = chain_id;
      abi_bind.chain_id  = chain_id;
      bindings_unsaved   = true;
   }
}

void store::write_bindings(const char* between) {
   core_bind.write(core_root);
   fault_point(between, current.head);
   abi_bind.write(abi_root);
}

void store::recover() {
   // Readers must leave an interrupted reset's old epoch before anything above the new head is removed.
   report.core = truncate_core_to(core_root, {current.head, current.slice_data_end, current.slice_index_len},
                                  &current.head_id, [&] {
                                     write_file_replace(published_path(core_root), current.serialize());
                                     fault_point("recovery_published", current.head);
                                  });
   if (report.core.changed())
      fc_ilog(log, "Recovered core storage to committed block ${b}: removed ${s} uncommitted slices, ${d} data bytes, "
                   "${i} index entries",
              ("b", current.head)("s", report.core.removed_slices.size())("d", report.core.data_bytes_cut)(
                  "i", report.core.index_entries_cut));
   report.abi_cut = truncate_abi_to(abi_root, current.abi_data_end, current.abi_index_len);
   if (report.abi_cut)
      fc_ilog(log, "Recovered the ABI cache to ${n} committed entries", ("n", current.abi_index_len));
}

void store::adopt() {
   const auto a = find_adoption_boundary(core_root);
   if (a.bounds.head > 0) {
      for (const auto* name : {"abis.index", "abis.dat"})
         if (!std::filesystem::exists(abi_root / name))
            throw data_corruption_exception("core storage holds history through block " +
                                            std::to_string(a.bounds.head) + " but " + (abi_root / name).string() +
                                            " is missing; restore the ABI cache that belongs to this store");
   }
   const auto [abi_end, abi_len] = abi_committed_bounds(abi_root, a.bounds.head);
   truncate_core_to(core_root, a.bounds, &a.head_id);
   truncate_abi_to(abi_root, abi_end, abi_len);

   manifest m;
   m.core_uuid       = core_bind.core_uuid;
   m.abi_uuid        = core_bind.abi_uuid;
   m.epoch           = 1;
   m.head            = a.bounds.head;
   m.slice_data_end  = a.bounds.slice_data_end;
   m.slice_index_len = a.bounds.slice_index_len;
   m.abi_index_len   = abi_len;
   m.abi_data_end    = abi_end;
   if (a.bounds.head > 0)
      m.head_id = a.head_id;

   write_bindings("core_binding_written");
   write_file_atomic_durable(manifest_path(core_root), m.serialize());
   current          = m;
   have_manifest    = true;
   bindings_unsaved = false;
   report.adopted = true;
   if (m.head > 0)
      fc_ilog(log, "Adopted existing store at block ${b} (store ${u})", ("b", m.head)("u", format_uuid(m.core_uuid)));
   else
      fc_ilog(log, "Initialized empty store ${u}", ("u", format_uuid(m.core_uuid)));
}

void store::append(const prepared_block& block) {
   for (const auto& rec : block.abis)
      abi->write(rec);
   core->append_compressed(block.block_num, block.compressed, block.glob_min, block.glob_max);
   std::memcpy(head_id.data(), block.id.data(), 32);
}

bool store::commit() {
   auto job = stage_commit();
   run_commit(job);
   return finish_commit(job);
}

commit_job store::stage_commit() {
   commit_job job;
   job.abi_extent  = abi->stage();
   job.core        = core->stage_sync();
   const auto& tail = job.core.tail;
   if (tail.head < staged.head)
      throw data_corruption_exception("core head " + std::to_string(tail.head) + " is below committed head " +
                                      std::to_string(staged.head));
   if (job.abi_extent.index_len < staged.abi_index_len || job.abi_extent.data_end < staged.abi_data_end)
      throw data_corruption_exception("the ABI cache shrank below its committed extent");

   job.next                 = staged;
   job.next.head            = tail.head;
   job.next.slice_data_end  = tail.slice_data_end;
   job.next.slice_index_len = tail.slice_index_len;
   job.next.abi_data_end    = job.abi_extent.data_end;
   job.next.abi_index_len   = job.abi_extent.index_len;
   job.next.abi_floor       = pending_floor;
   if (tail.head != staged.head)
      job.next.head_id = head_id;
   job.changed = !(job.next == staged);
   staged      = job.next;
   return job;
}

void store::run_commit(commit_job& job) const {
   const auto start = std::chrono::steady_clock::now();
   abi->sync_files();
   fault_point("abi_synced", job.core.tail.head);
   run_slice_sync(job.core);
   fault_point("core_synced", job.core.tail.head);
   job.fsync_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
   if (!job.changed)
      return;

   const auto&        next = job.next;
   atomic_write_steps steps;
   steps.after_rename   = [&] { fault_point("manifest_renamed", next.head); };
   steps.after_dir_sync = [&] { fault_point("manifest_dir_synced", next.head); };
   write_file_atomic_durable(manifest_path(core_root), next.serialize(), steps);
   write_file_replace(published_path(core_root), next.serialize());
   fault_point("published_renamed", next.head);
}

bool store::finish_commit(const commit_job& job) {
   fsync_seconds = job.fsync_seconds;
   if (!job.changed)
      return false;
   current = job.next;
   return true;
}

void publish_job::run(store& out) {
   for (const auto* block : blocks) {
      const auto head = out.written_head();
      const auto id   = out.written_head_id();
      if (head > 0 && std::memcmp(block->parent.data(), id.data(), id.size()) != 0)
         throw data_corruption_exception("buffered block " + std::to_string(block->block_num) +
                                         " does not descend from block " + std::to_string(head) + " " +
                                         hex(id.data(), id.size()));
      out.append(*block);
   }
   commit = out.stage_commit();
   out.run_commit(commit);
}

void store::close() {
   if (core)
      core->close();
   core.reset();
   abi.reset();
   abi_lock.reset();
   core_lock.reset();
}

} // namespace eosio::roborovski_writer
