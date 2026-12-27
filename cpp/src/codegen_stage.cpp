#include "warpdb/codegen_internal.hpp"

namespace warpdb::codegen_detail {

std::string Codegen::generate_stage_namespace(const StageSpec& st, const MultiStagePlan& msp, bool is_final, bool global_gs) {
    uses_gs_ = global_gs;
    std::string sid = std::to_string(st.stage_id);
    out_ << "namespace stg_" << sid << " {\n";
    emit_udfs_and_dicts(false);
    if (p_.is_aggregate) emit_agg_structs();
    if (!p_.joins.empty()) emit_join_structs();
    if (p_.has_windows) emit_window_structs();
    emit_output_row_struct();
    emit_output_writer_fn(is_final);
    if (!is_final) {
        out_ << "static __attribute__((noinline)) void pack_stage_out(const std::vector<OutputRow>& rows, StageOut_" << sid << "& dst";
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
                out_ << "    { char tb[12]; const char* p = gs_bytes(rows[0].c" << oi0 << ", tb); dst.val_str.assign(p, rows[0].c" << oi0 << ".len); }\n";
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
                    int64_t lrgs = (ls == 0 ? p_.probe_table : p_.joins[static_cast<size_t>(ls - 1)].build_table)->row_group_size;
                    std::string lf = "s" + std::to_string(ls) + "_c" + std::to_string(lci);
                    out_ << "    { StrLz4Rg dec; dst.c" << vi << ".resize(n_out); dst.c" << vi << "_b.clear();\n"
                         << "      std::vector<std::pair<int32_t, size_t>> ord(n_out);\n"
                         << "      for (size_t i = 0; i < n_out; ++i) ord[i] = {rows[i].c" << oi << ", i};\n"
                         << "      std::sort(ord.begin(), ord.end());\n"
                         << "      for (const auto& pr : ord) {\n"
                         << "          size_t i = pr.second;\n"
                         << "          GSView g = dec.decode_single(lzc." << lf << "_raw, pr.first, " << lrgs << "LL, lzc.rows_" << ls << ");\n"
                         << "          dst.c" << vi << "[i].len = g.len; dst.c" << vi << "[i].prefix = g.prefix;\n"
                         << "          if (g.len <= 12) { dst.c" << vi << "[i].offset = 0; std::memcpy(dst.c" << vi << "[i].inline_tail, g.inline_tail, 8); }\n"
                         << "          else { dst.c" << vi << "[i].offset = dst.c" << vi << "_b.size(); dst.c" << vi << "_b.insert(dst.c" << vi << "_b.end(), g.ptr, g.ptr + g.len); }\n"
                         << "      } }\n";
                } else if (oc.expr->dtype == WarpType::GERMAN_STRING) {
                    out_ << "    dst.c" << vi << ".resize(n_out); dst.c" << vi << "_b.clear();\n"
                         << "    for (size_t i = 0; i < n_out; ++i) {\n"
                         << "        const GSView& g = rows[i].c" << oi << ";\n"
                         << "        dst.c" << vi << "[i].len = g.len; dst.c" << vi << "[i].prefix = g.prefix;\n"
                         << "        if (g.len <= 12) { dst.c" << vi << "[i].offset = 0; std::memcpy(dst.c" << vi << "[i].inline_tail, g.inline_tail, 8); }\n"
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
    out_ << "static __attribute__((noinline)) void run(const DiskInputs& din, StageStore& sst, const QueryParams& prm, const char* rg_file, unsigned req_threads, const char* out_dir, bool quiet, double t_exec_start) {\n"
         << "    (void)din; (void)sst; (void)prm; (void)rg_file; (void)out_dir; (void)quiet; (void)t_exec_start;\n";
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
    collect_stage_scalar_ids(p_.probe_filter, sc_ids);
    collect_stage_scalar_ids(p_.post_join_filter, sc_ids);
    collect_stage_scalar_ids(p_.having, sc_ids);
    for (const auto& js : p_.joins) {
        for (const auto& k : js.probe_keys) collect_stage_scalar_ids(k, sc_ids);
        for (const auto& k : js.build_keys) collect_stage_scalar_ids(k, sc_ids);
        collect_stage_scalar_ids(js.build_filter, sc_ids);
        collect_stage_scalar_ids(js.post_filter, sc_ids);
        collect_stage_scalar_ids(js.asof_probe_expr, sc_ids);
        collect_stage_scalar_ids(js.asof_build_expr, sc_ids);
    }
    for (const auto& ws : p_.windows) {
        collect_stage_scalar_ids(ws.arg, sc_ids);
        collect_stage_scalar_ids(ws.default_expr, sc_ids);
        for (const auto& pe : ws.partition_by) collect_stage_scalar_ids(pe, sc_ids);
        for (const auto& oe : ws.order_by) collect_stage_scalar_ids(oe.expr, sc_ids);
    }
    for (const auto& gk : p_.group_keys) collect_stage_scalar_ids(std::get<1>(gk), sc_ids);
    for (const auto& ag : p_.aggregates) collect_stage_scalar_ids(ag.arg, sc_ids);
    for (const auto& oc : p_.outputs) collect_stage_scalar_ids(oc.expr, sc_ids);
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
    for (size_t s = 0; s < n_slots; ++s) {
        const auto& inp = st.slot_inputs[s];
        const auto& stbl = (s == 0) ? p_.probe_table : p_.joins[s - 1].build_table;
        for (const auto& cm : p_.cols_used_per_slot[s]) {
            std::string pfx = "_g_s" + std::to_string(s) + "_c" + std::to_string(cm.index);
            if (cm.phys_encoding == PhysEncoding::CONSTANT) continue;
            if (inp.is_stage) {
                std::string src = "sst.st_" + std::to_string(inp.index);
                if (cm.dtype == WarpType::GERMAN_STRING) {
                    out_ << "    const DiskGS* __restrict " << pfx << " = " << src << ".c" << cm.index << ".data();\n"
                         << "    const char* __restrict " << pfx << "_b = " << src << ".c" << cm.index << "_b.data();\n";
                } else {
                    out_ << "    const " << cpp_type_name(cm.dtype) << "* __restrict " << pfx << " = " << src << ".c" << cm.index << ".data();\n";
                }
                if (cm.has_nulls) {
                    out_ << "    const uint8_t* __restrict " << pfx << "_v = " << src << ".v" << cm.index << ".data();\n";
                }
            } else {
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
            }
        }
        if (s == 0 && !inp.is_stage && stbl && !stbl->tombstone_file.empty()) {
            out_ << "    const uint64_t* __restrict _g_s0_tomb = nullptr;\n";
        }
    }

    // Compute active_rgs (statically baked when non-parameterized disk probe has pruned RGs -> zero temp file I/O!)
    if (bake_static_rgs_ && !st.slot_inputs[0].is_stage && p_.zone_maps.pruned_row_groups > 0 && msp.params.empty()) {
        if (p_.zone_maps.active_rg_indices.empty()) {
            out_ << "    std::vector<int32_t> active_rgs;\n";
        } else {
            out_ << "    static const int32_t kStaticRgs[] = {";
            for (size_t ri = 0; ri < p_.zone_maps.active_rg_indices.size(); ++ri) {
                if (ri) out_ << ",";
                out_ << p_.zone_maps.active_rg_indices[ri];
            }
            out_ << "};\n    std::vector<int32_t> active_rgs(kStaticRgs, kStaticRgs + " << p_.zone_maps.active_rg_indices.size() << "ULL);\n";
        }
    } else if (!st.slot_inputs[0].is_stage && is_final) {
        out_ << "    std::vector<int32_t> active_rgs = load_active_rgs(rg_file, t_rows[0], rg_size);\n";
    } else {
        out_ << "    std::vector<int32_t> active_rgs = load_active_rgs(nullptr, t_rows[0], rg_size);\n";
    }
    out_ << "    unsigned nthreads = req_threads;\n"
         << "    if (active_rgs.size() < nthreads && !active_rgs.empty()) nthreads = static_cast<unsigned>(active_rgs.size());\n"
         << "    if (nthreads == 0) nthreads = 1;\n";
    for (const auto& fl : full_lz4_cols) {
        size_t fs = std::get<0>(fl);
        int32_t fci = std::get<1>(fl);
        int64_t frgs = std::get<2>(fl);
        std::string pfx = "_g_s" + std::to_string(fs) + "_c" + std::to_string(fci);
        out_ << "    " << pfx << "_lzdec.load_parallel(" << pfx << "_raw, t_rows[" << fs << "], " << frgs << "LL, nthreads);\n"
             << "    " << pfx << " = " << pfx << "_lzdec.dgs.data();\n"
             << "    " << pfx << "_b = " << pfx << "_lzdec.blob.data();\n";
    }
    emit_hoist_worker_ptrs("    ", false);

    if (!p_.joins.empty()) emit_join_builds();
    if (p_.has_windows) {
        emit_window_pipeline();
    } else if (p_.is_aggregate && p_.group_keys.empty()) {
        if (can_use_fast_4way_global_agg()) emit_fast_4way_global_agg();
        else emit_general_global_agg();
    } else if (p_.is_aggregate && !p_.group_keys.empty()) {
        if (p_.dense_agg_range.has_value()) emit_dense_array_group_agg();
        else if (p_.use_sorted_streaming_agg) emit_sorted_streaming_agg();
        else if (p_.use_radix_agg) emit_radix_group_agg();
        else emit_thread_local_group_agg();
    } else {
        emit_unaggregated_scan();
    }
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
        out_ << "    double exec_ms = warp_now_ms() - t_exec_start;\n"
             << "    if (!WARP_CANCELLED()) write_output_rows(rows, out_dir, quiet, exec_ms, nthreads" << (lazy_out_lz4_cols_.empty() ? "" : ", lzc") << ");\n";
    } else {
        out_ << "    if (!WARP_CANCELLED()) pack_stage_out(rows, sst.st_" << sid << (lazy_out_lz4_cols_.empty() ? "" : ", lzc") << ");\n";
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

    bool any_gs = false, any_date = false, any_lz4 = false, any_json = false, any_regex = false, any_spill = (msp.memory_limit_bytes > 0), any_nested = false;
    std::map<std::string, std::shared_ptr<UdfSpec>> all_udfs;
    size_t n_disk = msp.disk_tables.size();
    std::vector<std::map<int32_t, ColumnMeta>> disk_cols(n_disk);
    for (const auto& st : msp.stages) {
        if (codegen_detail::plan_uses_german_strings(st.plan) || st.scalar_type == WarpType::GERMAN_STRING) any_gs = true;
        if (codegen_detail::plan_uses_date_funcs(st.plan)) any_date = true;
        if (codegen_detail::plan_uses_str_lz4(st.plan)) any_lz4 = true;
        if (codegen_detail::plan_uses_json_funcs(st.plan)) any_json = true;
        if (codegen_detail::plan_needs_std_regex(st.plan, cg_opts.use_re_plugin)) any_regex = true;
        if (codegen_detail::plan_uses_nested_types(st.plan)) any_nested = true;
        if (st.plan.memory_limit_bytes > 0) any_spill = true;
        for (const auto& u : st.plan.udfs_used) all_udfs[u->cpp_fn_name] = u;
        for (size_t s = 0; s < st.slot_inputs.size() && s < st.plan.cols_used_per_slot.size(); ++s) {
            if (!st.slot_inputs[s].is_stage) {
                int32_t di = st.slot_inputs[s].index;
                for (const auto& cm : st.plan.cols_used_per_slot[s]) {
                    if (cm.phys_encoding != PhysEncoding::CONSTANT) {
                        disk_cols[static_cast<size_t>(di)][cm.index] = cm;
                    }
                }
            }
        }
    }

    std::ostringstream out;
    out << codegen_detail::Codegen(msp.stages.back().plan, bake_table_paths, bake_static_rgs, cg_opts).generate_preamble_only(any_gs, any_date, any_lz4, any_json, any_regex, any_spill, any_nested);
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
    out << "struct DiskInputs {\n"
        << "    int64_t d_rows[" << std::max<size_t>(1, n_disk) << "] = {};\n";
    for (size_t d = 0; d < n_disk; ++d) {
        for (const auto& kv : disk_cols[d]) {
            const auto& cm = kv.second;
            std::string f = "d" + std::to_string(d) + "_c" + std::to_string(cm.index);
            if (cm.dtype == WarpType::GERMAN_STRING) {
                if (cm.phys_encoding == PhysEncoding::STR_LZ4) {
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
        }
    }
    out << "};\n\n";

    // Intermediate in-RAM StageOut structs
    for (size_t si = 0; si + 1 < msp.stages.size(); ++si) {
        const auto& st = msp.stages[si];
        out << "struct StageOut_" << st.stage_id << " {\n";
        if (st.is_scalar) {
            if (st.scalar_type == WarpType::GERMAN_STRING) {
                out << "    std::string val_str;\n    uint8_t ok = 0;\n";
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
                    out << "    std::vector<DiskGS> c" << vi << ";\n"
                        << "    std::vector<char> c" << vi << "_b;\n";
                } else {
                    out << "    std::vector<" << cpp_type_name(oc.expr->dtype) << "> c" << vi << ";\n";
                }
                if (oc.expr->nullable) {
                    out << "    std::vector<uint8_t> v" << vi << ";\n";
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
        out << codegen_detail::Codegen(msp.stages[si].plan, bake_table_paths, bake_static_rgs, cg_opts).generate_stage_namespace(msp.stages[si], msp, is_final, any_gs);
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
        << "    QueryParams prm{};\n"
        << "    for (int a = 1; a < argc; ++a) {\n"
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
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = gs_from_cstr(argv[++a]);\n";
        } else if (is_float(kv.second)) {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtod(argv[++a], nullptr));\n";
        } else {
            out << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtoll(argv[++a], nullptr, 10));\n";
        }
    }
    out << "    }\n    if (out_shm_fd >= 0 && out_shm_sz > 0) warp_init_out_shm(out_shm_fd, out_shm_sz);\n    unsigned default_nthreads = nthreads;\n";
    for (size_t d = 0; d < n_disk; ++d) {
        out << "    if (!t_dirs[" << d << "]) { std::fprintf(stderr, \"warpdb: missing table dir " << d << "\\n\"); return 2; }\n";
    }
    out << "    char fpath[1024];\n";
    for (size_t d = 0; d < n_disk; ++d) {
        for (const auto& kv : disk_cols[d]) {
            const auto& cm = kv.second;
            std::string f = "d" + std::to_string(d) + "_c" + std::to_string(cm.index);
            out << "    MmapBuf " << f << "_mb; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.data_file << "\", t_dirs[" << d << "]); " << f << "_mb.open_ro(fpath);\n";
            if (cm.dtype == WarpType::GERMAN_STRING) {
                if (cm.phys_encoding == PhysEncoding::STR_LZ4) {
                    out << "    din." << f << "_raw = static_cast<const uint8_t*>(" << f << "_mb.ptr);\n";
                } else {
                    out << "    din." << f << " = static_cast<const DiskGS*>(" << f << "_mb.ptr);\n"
                        << "    MmapBuf " << f << "_bb; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.blob_file << "\", t_dirs[" << d << "]); " << f << "_bb.open_ro(fpath);\n"
                        << "    din." << f << "_b = static_cast<const char*>(" << f << "_bb.ptr);\n";
                }
            } else {
                out << "    din." << f << " = static_cast<const " << codegen_detail::Codegen::phys_cpp_type(cm) << "*>(" << f << "_mb.ptr);\n";
            }
            if (cm.has_nulls && !cm.valid_file.empty()) {
                out << "    MmapBuf " << f << "_mv; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.valid_file << "\", t_dirs[" << d << "]); " << f << "_mv.open_ro(fpath);\n"
                    << "    din." << f << "_v = static_cast<const uint8_t*>(" << f << "_mv.ptr);\n";
            }
        }
    }
    out << "    auto run_once = [&]() {\n"
        << "        StageStore sst{};\n"
        << "        double t_exec_start = warp_now_ms();\n";
    if (any_spill) {
        out << "        if (g_mem_limit == 0) g_mem_limit = " << msp.memory_limit_bytes << "ULL;\n"
            << "        g_spill_bytes.store(0, std::memory_order_relaxed);\n"
            << "        g_spill_files.store(0, std::memory_order_relaxed);\n";
    }
    for (size_t si = 0; si < msp.stages.size(); ++si) {
        bool is_final = (si + 1 == msp.stages.size());
        out << "        if (!WARP_CANCELLED()) stg_" << msp.stages[si].stage_id << "::run(din, sst, prm, "
            << (is_final ? "rg_file" : "nullptr") << ", nthreads, "
            << (is_final ? "out_dir" : "nullptr") << ", quiet, t_exec_start);\n";
    }
    out << "    };\n"
        << "    if (!serve_mode) { run_once(); std::fflush(nullptr); _exit(WARP_CANCELLED() ? 130 : 0); }\n"
        << "    char req_line[8192];\n"
        << "    while (std::fgets(req_line, sizeof(req_line), stdin)) {\n"
        << "        size_t rlen = std::strlen(req_line);\n"
        << "        while (rlen > 0 && (req_line[rlen - 1] == '\\n' || req_line[rlen - 1] == '\\r')) req_line[--rlen] = '\\0';\n"
        << "        if (rlen == 0 || std::strcmp(req_line, \"QUIT\") == 0) break;\n"
        << "        char* fields[64]; int nf = 0; char* cur_p = req_line;\n"
        << "        while (nf < 64) { fields[nf++] = cur_p; char* tab = std::strchr(cur_p, '\\t'); if (!tab) break; *tab = '\\0'; cur_p = tab + 1; }\n"
        << "        if (nf < 3) break;\n"
        << "        out_dir = fields[0];\n"
        << "        rg_file = (std::strcmp(fields[1], \"-\") == 0) ? nullptr : fields[1];\n"
        << "        unsigned req_t = static_cast<unsigned>(std::strtoul(fields[2], nullptr, 10));\n"
        << "        nthreads = (req_t > 0) ? req_t : default_nthreads;\n";
    int pord = 0;
    for (const auto& kv : msp.params) {
        int fidx = 3 + pord++;
        if (kv.second == WarpType::GERMAN_STRING) {
            out << "        if (nf > " << fidx << ") prm.param_" << kv.first << " = gs_from_cstr(fields[" << fidx << "]);\n";
        } else if (is_float(kv.second)) {
            out << "        if (nf > " << fidx << ") prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtod(fields[" << fidx << "], nullptr));\n";
        } else {
            out << "        if (nf > " << fidx << ") prm.param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtoll(fields[" << fidx << "], nullptr, 10));\n";
        }
    }
    out << "        run_once();\n"
        << "        if (WARP_CANCELLED()) std::fputs(\"CANCELLED\\n\", stdout);\n"
        << "        else if (g_out_shm_used > 0) std::fprintf(stdout, \"OK_SHM %zu\\n\", g_out_shm_used);\n"
        << "        else std::fputs(\"OK\\n\", stdout);\n"
        << "        std::fflush(stdout);\n    }\n"
        << "    std::fflush(nullptr); _exit(0);\n}\n";
    return out.str();
}

}  // namespace warpdb
