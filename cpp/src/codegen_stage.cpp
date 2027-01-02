#include "warpdb/codegen_internal.hpp"

namespace warpdb::codegen_detail {

std::string Codegen::generate_stage_namespace(const StageSpec& st, const MultiStagePlan& msp, bool is_final, bool global_gs, bool global_spill) {
    is_substage_ = true;
    uses_gs_ = global_gs;
    uses_spill_ = uses_spill_ || global_spill;
    std::string sid = std::to_string(st.stage_id);
    out_ << "namespace stg_" << sid << " {\n";
    emit_udfs_and_dicts(false);
    if (p_.is_aggregate) emit_agg_structs();
    if (!p_.joins.empty()) emit_join_structs();
    if (p_.has_windows) emit_window_structs();
    emit_output_row_struct();
    emit_output_writer_fn(is_final);
    if (!is_final) {
        out_ << "static __attribute__((noinline)) void pack_stage_out(const WarpVec<OutputRow>& rows, StageOut_" << sid << "& dst";
        if (!lazy_out_lz4_cols_.empty()) out_ << ", const LazyLz4Ctx& lzc";
        out_ << ") {\n";
        if (st.is_scalar) {
            size_t oi0 = visible_out_indices_.empty() ? 0 : visible_out_indices_[0];
            const auto& oc0 = p_.outputs[oi0];
            out_ << "    if (rows.empty()) { dst.ok = 0; return; }\n";
            if (oc0.expr->nullable) {
                out_ << "    dst.ok = rows[0].v" << oi0 << ";\n";
                out_ << "    if (!dst.ok) return;\n";
            } else {
                out_ << "    dst.ok = 1;\n";
            }
            if (st.scalar_type == WarpType::GERMAN_STRING) {
                auto lzit = lazy_out_col_.find(oi0);
                if (lzit != lazy_out_col_.end()) {
                    int32_t ls = lzit->second.first, lci = lzit->second.second;
                    const ColumnMeta* lcm = col_meta_for(ls, lci);
                    bool is_fsst = lcm && lcm->phys_encoding == PhysEncoding::STR_FSST;
                    int64_t lrgs = (ls == 0 ? p_.probe_table : p_.joins[static_cast<size_t>(ls - 1)].build_table)->row_group_size;
                    std::string lf = "s" + std::to_string(ls) + "_c" + std::to_string(lci);
                    if (is_fsst) {
                        out_ << "    { GSView g = fsst_decode_single_raw(lzc." << lf << "_raw, rows[0].c" << oi0 << "); char tb[12]; const char* p = gs_bytes(g, tb); dst.val_str.assign(p, p + g.len); }\n";
                    } else {
                        out_ << "    { StrLz4Rg dec; GSView g = dec.decode_single(lzc." << lf << "_raw, rows[0].c" << oi0 << ", " << lrgs << "LL, lzc.rows_" << ls << "); char tb[12]; const char* p = gs_bytes(g, tb); dst.val_str.assign(p, p + g.len); }\n";
                    }
                } else {
                    out_ << "    { char tb[12]; const char* p = gs_bytes(rows[0].c" << oi0 << ", tb); dst.val_str.assign(p, p + rows[0].c" << oi0 << ".len); }\n";
                }
            } else {
                out_ << "    dst.val = static_cast<" << cpp_type_name(st.scalar_type) << ">(rows[0].c" << oi0 << ");\n";
            }
        } else if (st.is_exists) {
            out_ << "    dst.val = " << (st.scalar_negated ? "uint8_t(rows.empty() ? 1 : 0)" : "uint8_t(rows.empty() ? 0 : 1)") << ";\n";
        } else {
            out_ << "    const size_t n_out = rows.size();\n"
                 << "    dst.num_rows = static_cast<int64_t>(n_out);\n";
            for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
                size_t oi = visible_out_indices_[vi];
                const auto& oc = p_.outputs[oi];
                auto lzit = lazy_out_col_.find(oi);
                if (lzit != lazy_out_col_.end()) {
                    int32_t ls = lzit->second.first, lci = lzit->second.second;
                    const ColumnMeta* lcm = col_meta_for(ls, lci);
                    bool is_fsst = lcm && lcm->phys_encoding == PhysEncoding::STR_FSST;
                    int64_t lrgs = (ls == 0 ? p_.probe_table : p_.joins[static_cast<size_t>(ls - 1)].build_table)->row_group_size;
                    std::string lf = "s" + std::to_string(ls) + "_c" + std::to_string(lci);
                    if (is_fsst) {
                        out_ << "    { FsstColView fv{}; fsst_init_view(fv, lzc." << lf << "_raw); dst.c" << vi << ".resize(n_out); dst.c" << vi << "_b.clear();\n"
                             << "      for (size_t i = 0; i < n_out; ++i) {\n"
                             << "          GSView g = fsst_decode_arena(fv, rows[i].c" << oi << ");\n"
                             << "          dst.c" << vi << "[i].len = g.len; dst.c" << vi << "[i].prefix = g.prefix;\n"
                             << "          if (g.len <= 12) { dst.c" << vi << "[i].offset = 0; warp_memcpy(dst.c" << vi << "[i].inline_tail, g.inline_tail, 8); }\n"
                             << "          else { dst.c" << vi << "[i].offset = dst.c" << vi << "_b.size(); dst.c" << vi << "_b.insert(dst.c" << vi << "_b.end(), g.ptr, g.ptr + g.len); }\n"
                             << "      } }\n";
                    } else {
                        out_ << "    { StrLz4Rg dec; dst.c" << vi << ".resize(n_out); dst.c" << vi << "_b.clear();\n"
                             << "      struct _LzOrd { int32_t first; size_t second; bool operator<(const _LzOrd& o) const { return first < o.first || (first == o.first && second < o.second); } };\n"
                             << "      WarpVec<_LzOrd> ord(n_out);\n"
                             << "      for (size_t i = 0; i < n_out; ++i) ord[i] = {rows[i].c" << oi << ", i};\n"
                             << "      warp_sort(ord.begin(), ord.end());\n"
                             << "      for (const auto& pr : ord) {\n"
                             << "          size_t i = pr.second;\n"
                             << "          GSView g = dec.decode_single(lzc." << lf << "_raw, pr.first, " << lrgs << "LL, lzc.rows_" << ls << ");\n"
                             << "          dst.c" << vi << "[i].len = g.len; dst.c" << vi << "[i].prefix = g.prefix;\n"
                             << "          if (g.len <= 12) { dst.c" << vi << "[i].offset = 0; warp_memcpy(dst.c" << vi << "[i].inline_tail, g.inline_tail, 8); }\n"
                             << "          else { dst.c" << vi << "[i].offset = dst.c" << vi << "_b.size(); dst.c" << vi << "_b.insert(dst.c" << vi << "_b.end(), g.ptr, g.ptr + g.len); }\n"
                             << "      } }\n";
                    }
                } else if (oc.expr->dtype == WarpType::GERMAN_STRING) {
                    out_ << "    dst.c" << vi << ".resize(n_out); dst.c" << vi << "_b.clear();\n"
                         << "    for (size_t i = 0; i < n_out; ++i) {\n"
                         << "        const GSView& g = rows[i].c" << oi << ";\n"
                         << "        dst.c" << vi << "[i].len = g.len; dst.c" << vi << "[i].prefix = g.prefix;\n"
                         << "        if (g.len <= 12) { dst.c" << vi << "[i].offset = 0; warp_memcpy(dst.c" << vi << "[i].inline_tail, g.inline_tail, 8); }\n"
                         << "        else { dst.c" << vi << "[i].offset = dst.c" << vi << "_b.size(); dst.c" << vi << "_b.insert(dst.c" << vi << "_b.end(), g.ptr, g.ptr + g.len); }\n"
                         << "    }\n";
                } else {
                    out_ << "    dst.c" << vi << ".resize(n_out);\n"
                         << "    for (size_t i = 0; i < n_out; ++i) dst.c" << vi << "[i] = rows[i].c" << oi << ";\n";
                }
                if (oc.expr->nullable) {
                    out_ << "    dst.v" << vi << ".resize(n_out);\n"
                         << "    for (size_t i = 0; i < n_out; ++i) dst.v" << vi << "[i] = rows[i].v" << oi << ";\n";
                }
            }
        }
        out_ << "}\n\n";
    }

    // Emit stage runner function (noinline to stay below FTLC's 4000 IR-inst caller_cap)
    if (opts_.emit_jit_entry) {
        out_ << "static __attribute__((noinline)) void run(const DiskInputs& din, StageStore& sst, const QueryParams& prm, WarpHostCtx* ctx, unsigned req_threads, double t_exec_start) {\n"
             << "    (void)din; (void)sst; (void)prm; (void)ctx; (void)t_exec_start;\n";
    } else {
        out_ << "static __attribute__((noinline)) void run(const DiskInputs& din, StageStore& sst, const QueryParams& prm, const char* rg_file, unsigned req_threads, const char* out_dir, bool quiet, double t_exec_start) {\n"
             << "    (void)din; (void)sst; (void)prm; (void)rg_file; (void)out_dir; (void)quiet; (void)t_exec_start;\n";
    }
    size_t n_slots = 1 + p_.joins.size();
    out_ << "    int64_t t_rows[" << n_slots << "] = {";
    for (size_t s = 0; s < n_slots; ++s) {
        if (s) out_ << ", ";
        const auto& inp = st.slot_inputs[s];
        if (inp.is_stage) out_ << "sst.st_" << inp.index << ".num_rows";
        else out_ << "din.d_rows[" << inp.index << "]";
    }
    out_ << "};\n    int64_t rg_size = " << p_.probe_table->row_group_size << "LL;\n";

    // Bind referenced stage scalars
    std::set<int32_t> sc_ids;
    collect_stage_scalar_ids(p_, sc_ids);
    for (int32_t k : sc_ids) {
        const auto& prod = msp.stages[static_cast<size_t>(k)];
        if (prod.is_exists) {
            out_ << "    uint8_t sc_" << k << " = sst.st_" << k << ".val;\n";
        } else if (prod.scalar_type == WarpType::GERMAN_STRING) {
            out_ << "    GSView sc_" << k << " = gs_lit(sst.st_" << k << ".val_str.data(), static_cast<uint32_t>(sst.st_" << k << ".val_str.size()));\n"
                 << "    uint8_t sc_" << k << "_ok = sst.st_" << k << ".ok;\n";
        } else {
            out_ << "    " << cpp_type_name(prod.scalar_type) << " sc_" << k << " = sst.st_" << k << ".val;\n"
                 << "    uint8_t sc_" << k << "_ok = sst.st_" << k << ".ok;\n";
        }
    }
    for (const auto& kv : p_.params) {
        out_ << "    " << cpp_type_name(kv.second) << " param_" << kv.first << " = prm.param_" << kv.first << ";\n";
    }

    // Bind pruned column pointers from DiskInputs or StageStore
    std::vector<std::tuple<size_t, int32_t, int64_t>> full_lz4_cols;
    bool need_stage_fpath = false;
    for (size_t s = 0; s < n_slots; ++s) {
        if (!st.slot_inputs[s].is_stage) {
            for (const auto& cm : p_.cols_used_per_slot[s]) if (is_nested(cm.dtype)) need_stage_fpath = true;
        }
    }
    if (need_stage_fpath && !opts_.emit_jit_entry) out_ << "    char fpath[4096];\n";
    for (size_t s = 0; s < n_slots; ++s) {
        const auto& inp = st.slot_inputs[s];
        const auto& stbl = (s == 0) ? p_.probe_table : p_.joins[s - 1].build_table;
        for (const auto& cm : p_.cols_used_per_slot[s]) {
            std::string pfx = "_g_s" + std::to_string(s) + "_c" + std::to_string(cm.index);
            if (cm.phys_encoding == PhysEncoding::CONSTANT) continue;
            if (inp.is_stage) {
                std::string src = "sst.st_" + std::to_string(inp.index);
                if (is_nested(cm.dtype)) {
                    out_ << "    const WarpNested* __restrict " << pfx << " = " << src << ".c" << cm.index << ".data();\n"
                         << "    auto _load_s" << s << "_c" << cm.index << " = [&](int64_t _r) -> WarpNested { return " << pfx << "[_r]; };\n";
                } else if (cm.dtype == WarpType::GERMAN_STRING) {
                    out_ << "    const DiskGS* __restrict " << pfx << " = " << src << ".c" << cm.index << ".data();\n"
                         << "    const char* __restrict " << pfx << "_b = " << src << ".c" << cm.index << "_b.data();\n";
                } else {
                    out_ << "    const " << cpp_type_name(cm.dtype) << "* __restrict " << pfx << " = " << src << ".c" << cm.index << ".data();\n";
                }
                if (cm.has_nulls) {
                    out_ << "    const uint8_t* __restrict " << pfx << "_v = " << src << ".v" << cm.index << ".data();\n";
                }
            } else {
                if (is_nested(cm.dtype)) {
                    if (opts_.emit_jit_entry) {
                        emit_nested_col_host(cm, s, pfx, "din.d_tables[" + std::to_string(inp.index) + "]->cols[" + std::to_string(cm.index) + "]", "req_threads");
                    } else {
                        emit_nested_col_mmap(cm, s, pfx, "din.d_dirs[" + std::to_string(inp.index) + "]", "req_threads");
                    }
                    emit_nested_col_loader(cm, pfx, "_load_s" + std::to_string(s) + "_c" + std::to_string(cm.index));
                    continue;
                }
                std::string dsrc = "din.d" + std::to_string(inp.index) + "_c" + std::to_string(cm.index);
                if (cm.dtype == WarpType::GERMAN_STRING) {
                    if (cm.phys_encoding == PhysEncoding::STR_LZ4) {
                        out_ << "    const uint8_t* __restrict " << pfx << "_raw = " << dsrc << "_raw;\n";
                        if (!is_streaming_or_lazy_lz4(static_cast<int32_t>(s), cm.index)) {
                            out_ << "    StrLz4Decompressed " << pfx << "_lzdec;\n"
                                 << "    const DiskGS* __restrict " << pfx << " = nullptr;\n"
                                 << "    const char* __restrict " << pfx << "_b = nullptr;\n";
                            full_lz4_cols.emplace_back(s, cm.index, stbl->row_group_size);
                        }
                    } else if (cm.phys_encoding == PhysEncoding::STR_FSST) {
                        out_ << "    const uint8_t* __restrict " << pfx << "_raw = " << dsrc << "_raw;\n";
                    } else {
                        out_ << "    const DiskGS* __restrict " << pfx << " = " << dsrc << ";\n"
                             << "    const char* __restrict " << pfx << "_b = " << dsrc << "_b;\n";
                    }
                } else {
                    out_ << "    const " << phys_cpp_type(cm) << "* __restrict " << pfx << " = " << dsrc << ";\n";
                }
                if (cm.has_nulls && !cm.valid_file.empty()) {
                    out_ << "    const uint8_t* __restrict " << pfx << "_v = " << dsrc << "_v;\n";
                }
                for (size_t pvi = 0; pvi < cm.parent_valid_files.size(); ++pvi) {
                    out_ << "    const uint8_t* __restrict " << pfx << "_pv" << pvi << " = " << dsrc << "_pv" << pvi << ";\n";
                }
            }
        }
        if (!inp.is_stage && stbl && !stbl->tombstone_file.empty() && !stbl->is_virtual) {
            out_ << "    const uint64_t* __restrict _g_s" << s << "_tomb = din.d" << inp.index << "_tomb;\n"
                 << "    size_t _g_s" << s << "_tomb_words = din.d" << inp.index << "_tomb_words;\n";
        }
    }

    // Compute active_rgs (statically baked when non-parameterized disk probe has pruned RGs, honoring --rg-file/ctx!)
    if (opts_.emit_jit_entry) {
        if (bake_static_rgs_ && !st.slot_inputs[0].is_stage && p_.zone_maps.pruned_row_groups > 0 && msp.params.empty()) {
            if (p_.zone_maps.active_rg_indices.empty()) {
                out_ << "    WarpRgCursor active_rgs = " << (is_final ? "(ctx->has_active_rgs ? make_rg_cursor_jit(ctx->active_rgs, ctx->active_rgs_len, true, t_rows[0], rg_size) : WarpRgCursor{nullptr, 0ULL})" : "WarpRgCursor{nullptr, 0ULL}") << ";\n";
            } else {
                out_ << "    static const int32_t kStaticRgs[] = {";
                for (size_t ri = 0; ri < p_.zone_maps.active_rg_indices.size(); ++ri) {
                    if (ri) out_ << ",";
                    out_ << p_.zone_maps.active_rg_indices[ri];
                }
                out_ << "};\n    WarpRgCursor active_rgs = " << (is_final ? "ctx->has_active_rgs ? make_rg_cursor_jit(ctx->active_rgs, ctx->active_rgs_len, true, t_rows[0], rg_size) : " : "")
                     << "WarpRgCursor{kStaticRgs, " << p_.zone_maps.active_rg_indices.size() << "ULL};\n";
            }
        } else if (!st.slot_inputs[0].is_stage && is_final) {
            out_ << "    WarpRgCursor active_rgs = make_rg_cursor_jit(ctx->active_rgs, ctx->active_rgs_len, ctx->has_active_rgs != 0U, t_rows[0], rg_size);\n";
        } else if (!st.slot_inputs[0].is_stage && !msp.params.empty()) {
            out_ << "    size_t _sr_len = 0; uint32_t _sr_has = 0;\n"
                 << "    const int32_t* _sr_ptr = warpdb_host_stage_active_rgs(ctx->out_handle, " << sid << ", &_sr_len, &_sr_has);\n"
                 << "    WarpRgCursor active_rgs = make_rg_cursor_jit(_sr_ptr, _sr_len, _sr_has != 0U, t_rows[0], rg_size);\n";
        } else {
            out_ << "    WarpRgCursor active_rgs = make_rg_cursor_jit(nullptr, 0, false, t_rows[0], rg_size);\n";
        }
    } else if (bake_static_rgs_ && !st.slot_inputs[0].is_stage && p_.zone_maps.pruned_row_groups > 0 && msp.params.empty()) {
        if (p_.zone_maps.active_rg_indices.empty()) {
            out_ << "    std::vector<int32_t> active_rgs = " << (is_final ? "(rg_file ? load_active_rgs(rg_file, t_rows[0], rg_size) : std::vector<int32_t>{})" : "std::vector<int32_t>{}") << ";\n";
        } else {
            out_ << "    static const int32_t kStaticRgs[] = {";
            for (size_t ri = 0; ri < p_.zone_maps.active_rg_indices.size(); ++ri) {
                if (ri) out_ << ",";
                out_ << p_.zone_maps.active_rg_indices[ri];
            }
            out_ << "};\n    std::vector<int32_t> active_rgs = " << (is_final ? "rg_file ? load_active_rgs(rg_file, t_rows[0], rg_size) : " : "")
                 << "std::vector<int32_t>(kStaticRgs, kStaticRgs + " << p_.zone_maps.active_rg_indices.size() << "ULL);\n";
        }
    } else if (!st.slot_inputs[0].is_stage && is_final) {
        out_ << "    std::vector<int32_t> active_rgs = load_active_rgs(rg_file, t_rows[0], rg_size);\n";
    } else {
        out_ << "    std::vector<int32_t> active_rgs = load_active_rgs(nullptr, t_rows[0], rg_size);\n";
    }
    out_ << "    unsigned nthreads = req_threads;\n";
    emit_sub_morsel_setup();
    for (const auto& fl : full_lz4_cols) {
        size_t fs = std::get<0>(fl);
        int32_t fci = std::get<1>(fl);
        int64_t frgs = std::get<2>(fl);
        std::string pfx = "_g_s" + std::to_string(fs) + "_c" + std::to_string(fci);
        out_ << "    " << pfx << "_lzdec.load_parallel(" << pfx << "_raw, t_rows[" << fs << "], " << frgs << "LL, req_threads);\n"
             << "    " << pfx << " = " << pfx << "_lzdec.dgs.data();\n"
             << "    " << pfx << "_b = " << pfx << "_lzdec.blob.data();\n";
    }
    emit_hoist_worker_ptrs("    ", false);

    emit_pipeline_dispatch();
    out_ << "    post_sort_limit(rows);\n";
    if (!lazy_out_lz4_cols_.empty()) {
        out_ << "    LazyLz4Ctx lzc{};\n";
        std::set<int32_t> lslots;
        for (const auto& sc : lazy_out_lz4_cols_) {
            out_ << "    lzc.s" << sc.first << "_c" << sc.second << "_raw = s" << sc.first << "_c" << sc.second << "_raw;\n";
            lslots.insert(sc.first);
        }
        for (int32_t ls : lslots) out_ << "    lzc.rows_" << ls << " = t_rows[" << ls << "];\n";
    }
    if (is_final) {
        out_ << "    double exec_ms = warp_now_ms() - t_exec_start;\n";
        if (opts_.emit_jit_entry) {
            out_ << "    if (!WARP_CANCELLED() && !warp_has_io_error()) write_output_rows_jit(rows, ctx, exec_ms, nthreads" << (lazy_out_lz4_cols_.empty() ? "" : ", lzc") << ");\n";
        } else {
            out_ << "    if (!WARP_CANCELLED() && !warp_has_io_error()) write_output_rows(rows, out_dir, quiet, exec_ms, nthreads" << (lazy_out_lz4_cols_.empty() ? "" : ", lzc") << ");\n";
        }
    } else {
        out_ << "    if (!WARP_CANCELLED() && !warp_has_io_error()) pack_stage_out(rows, sst.st_" << sid << (lazy_out_lz4_cols_.empty() ? "" : ", lzc") << ");\n";
    }
    out_ << "}\n} // namespace stg_" << sid << "\n\n";
    return out_.str();
}

}  // namespace warpdb::codegen_detail

namespace warpdb {

std::string generate_multistage_cpp(const MultiStagePlan& msp, bool bake_table_paths, bool bake_static_rgs, CodegenOptions cg_opts) {
    if (msp.stages.empty()) throw std::runtime_error("Empty MultiStagePlan");
    if (msp.stages.size() == 1 && !msp.stages[0].is_scalar && !msp.stages[0].is_exists) {
        return generate_query_cpp(msp.stages[0].plan, bake_table_paths, bake_static_rgs, cg_opts);
    }

    codegen_detail::CodegenNeeds all_needs{};
    all_needs.uses_spill = (msp.memory_limit_bytes > 0);
    all_needs.needs_vec = true;
    all_needs.needs_atomic = true;
    all_needs.needs_move_swap = true;
    std::map<std::string, std::shared_ptr<UdfSpec>> all_udfs;
    size_t n_disk = msp.disk_tables.size();
    std::vector<std::map<int32_t, ColumnMeta>> disk_cols(n_disk);
    std::vector<std::string> stage_bodies;
    stage_bodies.reserve(msp.stages.size());
    for (size_t si = 0; si < msp.stages.size(); ++si) {
        const auto& st = msp.stages[si];
        codegen_detail::Codegen st_cg(st.plan, bake_table_paths, bake_static_rgs, cg_opts);
        all_needs.merge_from(st_cg.needs());
        if (is_gs_backed(st.scalar_type)) all_needs.uses_gs = true;
        if (st.scalar_type == WarpType::UUID) all_needs.uses_uuid = true;
        if (st.scalar_type == WarpType::INTERVAL) all_needs.uses_interval = true;
        if (st.scalar_type == WarpType::INET) all_needs.uses_inet = true;
        if (st.plan.memory_limit_bytes > 0) all_needs.uses_spill = true;
        for (const auto& u : st.plan.udfs_used) all_udfs[u->cpp_fn_name] = u;
        for (size_t s = 0; s < st.slot_inputs.size() && s < st.plan.cols_used_per_slot.size(); ++s) {
            if (!st.slot_inputs[s].is_stage) {
                int32_t di = st.slot_inputs[s].index;
                for (const auto& cm : st.plan.cols_used_per_slot[s]) {
                    if (cm.phys_encoding != PhysEncoding::CONSTANT && !is_nested(cm.dtype)) {
                        disk_cols[static_cast<size_t>(di)][cm.index] = cm;
                    }
                }
            }
        }
    }
    for (const auto& kv : msp.params) {
        if (is_gs_backed(kv.second)) all_needs.uses_gs = true;
        if (kv.second == WarpType::UUID) all_needs.uses_uuid = true;
        if (kv.second == WarpType::INTERVAL) all_needs.uses_interval = true;
        if (kv.second == WarpType::INET) { all_needs.uses_inet = true; all_needs.uses_gs = true; }
        if (is_decimal(kv.second)) all_needs.needs_dec128_helpers = true;
    }
    if (all_needs.uses_spill && all_needs.uses_gs) {
        all_needs.needs_gs_arena = true;
        all_needs.needs_gs_basic = true;
    }
    bool any_gs = all_needs.uses_gs;
    bool any_regex = all_needs.uses_regex;
    bool any_spill = all_needs.uses_spill;

    std::ostringstream out;
    out << codegen_detail::Codegen(msp.stages.back().plan, bake_table_paths, bake_static_rgs, cg_opts).generate_preamble_only(all_needs);
    for (const auto& kv : all_udfs) {
        out << kv.second->emit_cpp(cg_opts.checked_udf_attr) << "\n\n";
    }

    // Shared parameter struct
    out << "struct QueryParams {\n";
    if (msp.params.empty()) {
        out << "    int _dummy = 0;\n";
    } else {
        for (const auto& kv : msp.params) {
            out << "    " << cpp_type_name(kv.second) << " param_" << kv.first << "{};\n";
        }
    }
    out << "};\n\n";

    // Deduplicated disk-table mmapped column pointers
    out << "struct DiskInputs {\n";
    if (cg_opts.emit_jit_entry) {
        out << "    const WarpHostTable* d_tables[" << std::max<size_t>(1, n_disk) << "] = {};\n";
    } else {
        out << "    const char* d_dirs[" << std::max<size_t>(1, n_disk) << "] = {};\n";
    }
    out << "    int64_t d_rows[" << std::max<size_t>(1, n_disk) << "] = {};\n";
    for (size_t d = 0; d < n_disk; ++d) {
        if (!msp.disk_tables[d].meta->tombstone_file.empty()) {
            out << "    const uint64_t* d" << d << "_tomb = nullptr;\n"
                << "    size_t d" << d << "_tomb_words = 0;\n";
        }
        for (const auto& kv : disk_cols[d]) {
            const auto& cm = kv.second;
            std::string f = "d" + std::to_string(d) + "_c" + std::to_string(cm.index);
            if (cm.dtype == WarpType::GERMAN_STRING) {
                if (cm.phys_encoding == PhysEncoding::STR_LZ4 || cm.phys_encoding == PhysEncoding::STR_FSST) {
                    out << "    const uint8_t* " << f << "_raw = nullptr;\n";
                } else {
                    out << "    const DiskGS* " << f << " = nullptr;\n"
                        << "    const char* " << f << "_b = nullptr;\n";
                }
            } else {
                out << "    const " << codegen_detail::Codegen::phys_cpp_type(cm) << "* " << f << " = nullptr;\n";
            }
            if (cm.has_nulls && !cm.valid_file.empty()) {
                out << "    const uint8_t* " << f << "_v = nullptr;\n";
            }
            for (size_t pvi = 0; pvi < cm.parent_valid_files.size(); ++pvi) {
                out << "    const uint8_t* " << f << "_pv" << pvi << " = nullptr;\n";
            }
        }
    }
    out << "};\n\n";

    // Intermediate in-RAM StageOut structs
    for (size_t si = 0; si + 1 < msp.stages.size(); ++si) {
        const auto& st = msp.stages[si];
        out << "struct StageOut_" << st.stage_id << " {\n";
        if (st.is_scalar) {
            if (st.scalar_type == WarpType::GERMAN_STRING) {
                out << "    WarpVec<char> val_str;\n    uint8_t ok = 0;\n";
            } else {
                out << "    " << cpp_type_name(st.scalar_type) << " val{};\n    uint8_t ok = 0;\n";
            }
        } else if (st.is_exists) {
            out << "    uint8_t val = 0;\n";
        } else {
            out << "    int64_t num_rows = 0;\n";
            size_t vi = 0;
            for (const auto& oc : st.plan.outputs) {
                if (oc.hidden_order_col) continue;
                if (oc.expr->dtype == WarpType::GERMAN_STRING) {
                    out << "    WarpVec<DiskGS> c" << vi << ";\n"
                        << "    WarpVec<char> c" << vi << "_b;\n";
                } else {
                    out << "    WarpVec<" << cpp_type_name(oc.expr->dtype) << "> c" << vi << ";\n";
                }
                if (oc.expr->nullable) {
                    out << "    WarpVec<uint8_t> v" << vi << ";\n";
                }
                ++vi;
            }
        }
        out << "};\n";
    }
    out << "struct StageStore {\n";
    for (size_t si = 0; si + 1 < msp.stages.size(); ++si) {
        out << "    StageOut_" << msp.stages[si].stage_id << " st_" << msp.stages[si].stage_id << ";\n";
    }
    out << "};\n\n";

    // Emit each stage inside its own namespace with a static noinline runner
    for (size_t si = 0; si < msp.stages.size(); ++si) {
        bool is_final = (si + 1 == msp.stages.size());
        out << codegen_detail::Codegen(msp.stages[si].plan, bake_table_paths, bake_static_rgs, cg_opts).generate_stage_namespace(msp.stages[si], msp, is_final, any_gs, any_spill);
    }

    // Identify build-only disk tables eligible for content-hashed .rodata baking (<= 256 rows, <= 16 KB)
    std::vector<uint8_t> disk_used_as_probe(n_disk, 0);
    for (const auto& st : msp.stages) {
        if (!st.slot_inputs.empty() && !st.slot_inputs[0].is_stage) {
            int32_t di = st.slot_inputs[0].index;
            if (di >= 0 && static_cast<size_t>(di) < n_disk) disk_used_as_probe[static_cast<size_t>(di)] = 1;
        }
    }
    std::vector<uint8_t> baked_disk(n_disk, 0);
    for (size_t d = 0; d < n_disk; ++d) {
        if (disk_used_as_probe[d]) continue;
        std::vector<ColumnMeta> used_vec;
        for (const auto& kv : disk_cols[d]) used_vec.push_back(kv.second);
        if (!used_vec.empty() && codegen_detail::Codegen::can_bake_tiny_table(msp.disk_tables[d].meta.get(), used_vec, bake_table_paths)) {
            baked_disk[d] = 1;
        }
    }

    if (cg_opts.emit_jit_entry) {
        out << "extern \"C\" int32_t warp_exec(WarpHostCtx* ctx) {\n"
            << "    if (!ctx || ctx->abi_version != " << kWarpHostAbiVersion << "U || ctx->n_tables < " << n_disk << "U) {\n"
            << "        if (ctx) warpdb_host_set_error(ctx->out_handle, \"warp_exec: invalid WarpHostCtx\");\n"
            << "        return -1;\n"
            << "    }\n"
            << "    WarpCallState _call_state{};\n"
            << "    _call_state.cancel_ptr = ctx->cancel_flag;\n"
            << "    _call_state.out_handle = ctx->out_handle;\n";
        if (all_needs.needs_gs_arena) {
            out << "    WarpVec<GSArena> _call_str_arenas(256);\n"
                << "    _call_state.str_arenas = _call_str_arenas.data();\n";
        }
        if (any_regex) {
            out << "    struct _RxArrGuard { std::unordered_map<std::string, WarpCachedRx>* p; ~_RxArrGuard() { delete[] p; } } _call_regex_caches{new std::unordered_map<std::string, WarpCachedRx>[256]};\n"
                << "    _call_state.regex_caches = _call_regex_caches.p;\n";
        }
        if (any_spill) {
            out << "    _call_state.mem_limit = ctx->memory_limit_bytes ? ctx->memory_limit_bytes : " << msp.memory_limit_bytes << "ULL;\n"
                << "    _call_state.spill_dir = (ctx->spill_dir && *ctx->spill_dir) ? ctx->spill_dir : \"/tmp\";\n";
        }
        out << "    WarpCallGuard _call_guard{&_call_state, 0U};\n"
            << "    unsigned nthreads = ctx->threads > 0U ? ctx->threads : warp_hw_threads();\n"
            << "    DiskInputs din{};\n"
            << "    QueryParams prm{};\n";
        for (size_t d = 0; d < n_disk; ++d) {
            out << "    din.d_tables[" << d << "] = &ctx->tables[" << d << "];\n";
            if (baked_disk[d]) {
                out << "    din.d_rows[" << d << "] = " << msp.disk_tables[d].meta->num_rows << "LL;\n";
            } else {
                out << "    din.d_rows[" << d << "] = ctx->tables[" << d << "].num_rows;\n";
            }
            if (!msp.disk_tables[d].meta->tombstone_file.empty()) {
                out << "    din.d" << d << "_tomb = ctx->tables[" << d << "].tombstone;\n"
                    << "    din.d" << d << "_tomb_words = (din.d" << d << "_tomb && din.d_rows[" << d << "] > 0) ? static_cast<size_t>((static_cast<uint64_t>(din.d_rows[" << d << "]) + 63ULL) >> 6) : 0ULL;\n";
            }
            for (const auto& kv : disk_cols[d]) {
                const auto& cm = kv.second;
                std::string f = "d" + std::to_string(d) + "_c" + std::to_string(cm.index);
                if (baked_disk[d] && codegen_detail::Codegen::emit_baked_tiny_col(out, *msp.disk_tables[d].meta, cm, f, "", "din." + f)) {
                    continue;
                }
                std::string cr = "ctx->tables[" + std::to_string(d) + "].cols[" + std::to_string(cm.index) + "]";
                if (cm.dtype == WarpType::GERMAN_STRING) {
                    if (cm.phys_encoding == PhysEncoding::STR_LZ4 || cm.phys_encoding == PhysEncoding::STR_FSST) {
                        out << "    din." << f << "_raw = static_cast<const uint8_t*>(" << cr << ".data);\n";
                    } else {
                        out << "    din." << f << " = static_cast<const DiskGS*>(" << cr << ".data);\n"
                            << "    din." << f << "_b = " << cr << ".blob;\n";
                    }
                } else {
                    out << "    din." << f << " = static_cast<const " << codegen_detail::Codegen::phys_cpp_type(cm) << "*>(" << cr << ".data);\n";
                }
                if (cm.has_nulls && !cm.valid_file.empty()) {
                    out << "    din." << f << "_v = " << cr << ".valid;\n";
                }
                for (size_t pvi = 0; pvi < cm.parent_valid_files.size(); ++pvi) {
                    out << "    din." << f << "_pv" << pvi << " = " << cr << ".parent_valid[" << pvi << "];\n";
                }
            }
        }
        if (!msp.params.empty()) {
            out << "    for (uint32_t _pi = 0; _pi < ctx->n_params; ++_pi) {\n"
                << "        const WarpHostParam& _p = ctx->params[_pi];\n";
            for (const auto& kv : msp.params) {
                out << "        if (_p.id == " << kv.first << ") {\n";
                if (kv.second == WarpType::GERMAN_STRING) {
                    out << "            prm.param_" << kv.first << " = gs_lit(_p.sval ? _p.sval : \"\", static_cast<uint32_t>(_p.slen));\n";
                } else if (is_float(kv.second)) {
                    out << "            prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(_p.dval);\n";
                } else if (kv.second == WarpType::DECIMAL128) {
                    out << "            prm.param_" << kv.first << " = (static_cast<__int128>(_p.i128_hi) << 64) | static_cast<__int128>(_p.i128_lo);\n";
                } else if (kv.second == WarpType::UUID) {
                    out << "            prm.param_" << kv.first << " = warp_uuid_from_u64pair(_p.i128_lo, _p.i128_hi);\n";
                } else if (kv.second == WarpType::INTERVAL) {
                    out << "            prm.param_" << kv.first << " = warp_interval_from_u64pair(_p.i128_lo, _p.i128_hi);\n";
                } else if (kv.second == WarpType::INET) {
                    out << "            prm.param_" << kv.first << " = warp_parse_inet_bytes(_p.sval ? _p.sval : \"\", _p.slen);\n";
                } else if (kv.second == WarpType::BYTEA) {
                    out << "            prm.param_" << kv.first << " = gs_lit(_p.sval ? _p.sval : \"\", static_cast<uint32_t>(_p.slen));\n";
                } else {
                    out << "            prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(_p.ival);\n";
                }
                out << "        }\n";
            }
            out << "    }\n";
        }
        out << "    StageStore sst{};\n"
            << "    double t_exec_start = warp_now_ms();\n";
        for (size_t si = 0; si < msp.stages.size(); ++si) {
            out << "    if (!WARP_CANCELLED() && !warp_has_io_error()) stg_" << msp.stages[si].stage_id << "::run(din, sst, prm, ctx, nthreads, t_exec_start);\n";
        }
        out << "    if (warp_has_io_error()) return -2;\n"
            << "    return WARP_CANCELLED() ? 130 : 0;\n}\n";
        return out.str();
    }

    // Unified main() with deduplicated mmap + single-pass run_once() + persistent --serve worker loop
    out << "int main(int argc, char** argv) {\n"
        << "    const char* t_dirs[" << std::max<size_t>(1, n_disk) << "] = {";
    if (n_disk == 0) {
        out << "nullptr";
    } else {
        for (size_t d = 0; d < n_disk; ++d) {
            if (d) out << ", ";
            if (bake_table_paths) out << "\"" << codegen_detail::cpp_escape(msp.disk_tables[d].meta->path) << "\"";
            else out << "nullptr";
        }
    }
    out << "};\n    DiskInputs din{};\n";
    for (size_t d = 0; d < n_disk; ++d) {
        out << "    din.d_rows[" << d << "] = " << msp.disk_tables[d].meta->num_rows << "LL;\n";
    }
    out << "    const char* out_dir = nullptr;\n"
        << "    const char* rg_file = nullptr;\n"
        << "    unsigned nthreads = warp_hw_threads();\n"
        << "    bool quiet = false;\n"
        << "    bool serve_mode = false;\n"
        << "    int out_shm_fd = -1;\n"
        << "    size_t out_shm_sz = 0;\n"
        << "    QueryParams prm{};\n";
    for (const auto& kv : msp.params) {
        if (kv.second == WarpType::GERMAN_STRING) {
            out << "    std::vector<char> param_buf_" << kv.first << ";\n";
        }
    }
    out << "    for (int a = 1; a < argc; ++a) {\n"
        << "        if (std::strcmp(argv[a], \"--out-dir\") == 0 && a + 1 < argc) out_dir = argv[++a];\n"
        << "        else if (std::strcmp(argv[a], \"--rg-file\") == 0 && a + 1 < argc) rg_file = argv[++a];\n"
        << "        else if (std::strcmp(argv[a], \"--threads\") == 0 && a + 1 < argc) nthreads = static_cast<unsigned>(std::strtoul(argv[++a], nullptr, 10));\n"
        << "        else if (std::strcmp(argv[a], \"--cancel-fd\") == 0 && a + 1 < argc) warp_init_cancel_fd(static_cast<int>(std::strtol(argv[++a], nullptr, 10)));\n"
        << "        else if (std::strcmp(argv[a], \"--out-shm-fd\") == 0 && a + 1 < argc) out_shm_fd = static_cast<int>(std::strtol(argv[++a], nullptr, 10));\n"
        << "        else if (std::strcmp(argv[a], \"--out-shm-bytes\") == 0 && a + 1 < argc) out_shm_sz = static_cast<size_t>(std::strtoull(argv[++a], nullptr, 10));\n"
        << "        else if (std::strcmp(argv[a], \"--format\") == 0 && a + 1 < argc) g_out_fmt = argv[++a];\n"
        << "        else if (std::strcmp(argv[a], \"--no-header\") == 0) g_no_header = true;\n"
        << "        else if (std::strcmp(argv[a], \"--quiet\") == 0) quiet = true;\n"
        << "        else if (std::strcmp(argv[a], \"--serve\") == 0) serve_mode = true;\n";
    if (any_spill) {
        out << "        else if (std::strcmp(argv[a], \"--mem-limit\") == 0 && a + 1 < argc) g_mem_limit = static_cast<uint64_t>(std::strtoull(argv[++a], nullptr, 10));\n"
            << "        else if (std::strcmp(argv[a], \"--spill-dir\") == 0 && a + 1 < argc) g_spill_dir = argv[++a];\n";
    }
    for (size_t d = 0; d < n_disk; ++d) {
        out << "        else if (std::strcmp(argv[a], \"--t" << d << "\") == 0 && a + 1 < argc) t_dirs[" << d << "] = argv[++a];\n"
            << "        else if (std::strcmp(argv[a], \"--t" << d << "-rows\") == 0 && a + 1 < argc) din.d_rows[" << d << "] = std::strtoll(argv[++a], nullptr, 10);\n";
    }
    for (const auto& kv : msp.params) {
        if (kv.second == WarpType::GERMAN_STRING) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = gs_from_wire_param_buf(argv[++a], param_buf_" << kv.first << ");\n";
        } else if (is_float(kv.second)) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtod(argv[++a], nullptr));\n";
        } else if (kv.second == WarpType::DECIMAL128) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = warp_parse_i128_cstr(argv[++a]);\n";
        } else if (kv.second == WarpType::UUID) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = warp_parse_uuid_cstr(argv[++a]);\n";
        } else if (kv.second == WarpType::INTERVAL) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = warp_parse_interval_cstr(argv[++a]);\n";
        } else if (kv.second == WarpType::INET) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) { const char* _s = argv[++a]; prm.param_" << kv.first << " = warp_parse_inet_bytes(_s, warp_strlen(_s)); }\n";
        } else if (kv.second == WarpType::BYTEA) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) { const char* _s = argv[++a]; prm.param_" << kv.first << " = gs_lit(_s, static_cast<uint32_t>(warp_strlen(_s))); }\n";
        } else {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtoll(argv[++a], nullptr, 10));\n";
        }
    }
    out << "    }\n    if (out_shm_fd >= 0 && out_shm_sz > 0) warp_init_out_shm(out_shm_fd, out_shm_sz);\n    unsigned default_nthreads = nthreads;\n";
    for (size_t d = 0; d < n_disk; ++d) {
        out << "    if (!t_dirs[" << d << "]) { std::fprintf(stderr, \"warpdb: missing table dir " << d << "\\n\"); return 2; }\n"
            << "    din.d_dirs[" << d << "] = t_dirs[" << d << "];\n";
    }
    out << "    char fpath[4096]; (void)fpath;\n";
    for (size_t d = 0; d < n_disk; ++d) {
        if (!msp.disk_tables[d].meta->tombstone_file.empty()) {
            out << "    MmapBuf d" << d << "_tomb_mb; std::snprintf(fpath, sizeof(fpath), \"%s/%s\", t_dirs[" << d << "], \"" << codegen_detail::cpp_escape(msp.disk_tables[d].meta->tombstone_file) << "\"); d" << d << "_tomb_mb.open_ro(fpath);\n"
                << "    din.d" << d << "_tomb = static_cast<const uint64_t*>(d" << d << "_tomb_mb.ptr);\n"
                << "    din.d" << d << "_tomb_words = d" << d << "_tomb_mb.bytes / sizeof(uint64_t);\n";
        }
        for (const auto& kv : disk_cols[d]) {
            const auto& cm = kv.second;
            std::string f = "d" + std::to_string(d) + "_c" + std::to_string(cm.index);
            if (baked_disk[d] && codegen_detail::Codegen::emit_baked_tiny_col(out, *msp.disk_tables[d].meta, cm, f, "", "din." + f)) {
                continue;
            }
            out << "    MmapBuf " << f << "_mb; std::snprintf(fpath, sizeof(fpath), \"%s/%s\", t_dirs[" << d << "], \"" << codegen_detail::cpp_escape(cm.data_file) << "\"); " << f << "_mb.open_ro(fpath);\n";
            if (cm.dtype == WarpType::GERMAN_STRING) {
                if (cm.phys_encoding == PhysEncoding::STR_LZ4 || cm.phys_encoding == PhysEncoding::STR_FSST) {
                    out << "    din." << f << "_raw = static_cast<const uint8_t*>(" << f << "_mb.ptr);\n";
                } else {
                    out << "    din." << f << " = static_cast<const DiskGS*>(" << f << "_mb.ptr);\n"
                        << "    MmapBuf " << f << "_bb; std::snprintf(fpath, sizeof(fpath), \"%s/%s\", t_dirs[" << d << "], \"" << codegen_detail::cpp_escape(cm.blob_file) << "\"); " << f << "_bb.open_ro(fpath);\n"
                        << "    din." << f << "_b = static_cast<const char*>(" << f << "_bb.ptr);\n";
                }
            } else {
                out << "    din." << f << " = static_cast<const " << codegen_detail::Codegen::phys_cpp_type(cm) << "*>(" << f << "_mb.ptr);\n";
            }
            if (cm.has_nulls && !cm.valid_file.empty()) {
                out << "    MmapBuf " << f << "_mv; std::snprintf(fpath, sizeof(fpath), \"%s/%s\", t_dirs[" << d << "], \"" << codegen_detail::cpp_escape(cm.valid_file) << "\"); " << f << "_mv.open_ro(fpath);\n"
                    << "    din." << f << "_v = static_cast<const uint8_t*>(" << f << "_mv.ptr);\n";
            }
            for (size_t pvi = 0; pvi < cm.parent_valid_files.size(); ++pvi) {
                out << "    MmapBuf " << f << "_pv" << pvi << "_mb; std::snprintf(fpath, sizeof(fpath), \"%s/%s\", t_dirs[" << d << "], \"" << codegen_detail::cpp_escape(cm.parent_valid_files[pvi]) << "\"); " << f << "_pv" << pvi << "_mb.open_ro(fpath);\n"
                    << "    din." << f << "_pv" << pvi << " = static_cast<const uint8_t*>(" << f << "_pv" << pvi << "_mb.ptr);\n";
            }
        }
    }
    out << "    auto run_once = [&]() {\n"
        << "        StageStore sst{};\n"
        << "        double t_exec_start = warp_now_ms();\n";
    if (any_gs) {
        out << "        g_arena_epoch.fetch_add(1, std::memory_order_relaxed);\n";
    }
    if (any_spill) {
        out << "        if (g_mem_limit == 0) g_mem_limit = " << msp.memory_limit_bytes << "ULL;\n"
            << "        g_spill_bytes.store(0, std::memory_order_relaxed);\n"
            << "        g_spill_files.store(0, std::memory_order_relaxed);\n"
            << "        __atomic_store_n(&g_warp_runtime_error, 0, __ATOMIC_RELAXED);\n";
    }
    for (size_t si = 0; si < msp.stages.size(); ++si) {
        bool is_final = (si + 1 == msp.stages.size());
        out << "        if (!WARP_CANCELLED()" << (any_spill ? " && !warp_has_io_error()" : "") << ") stg_" << msp.stages[si].stage_id << "::run(din, sst, prm, "
            << (is_final ? "rg_file" : "nullptr") << ", nthreads, "
            << (is_final ? "out_dir" : "nullptr") << ", quiet, t_exec_start);\n";
    }
    out << "    };\n";
    codegen_detail::Codegen::emit_serve_loop_footer(out, msp.params, "prm.param_", any_gs, any_spill);
    return out.str();
}

}  // namespace warpdb
