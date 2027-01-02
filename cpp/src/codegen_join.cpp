#include "warpdb/codegen_internal.hpp"

namespace warpdb::codegen_detail {

bool Codegen::is_dense_asof(const JoinStep& js, int64_t& alo, int64_t& ahi) {
    if (!js.build_table || js.build_keys.size() != 1 || !is_integer(js.key_types[0]) || js.build_keys[0]->kind != ExprIR::Kind::ColRef) return false;
    const auto& bcm = js.build_table->columns[static_cast<size_t>(js.build_keys[0]->col_index)];
    if (bcm.zone_maps.empty() || bcm.zone_maps.size() != static_cast<size_t>(js.build_table->num_row_groups())) return false;
    bool any = false;
    for (const auto& z : bcm.zone_maps) {
        if (!z.has_bounds || z.is_float) return false;
        if (!any) { alo = z.min_i; ahi = z.max_i; any = true; }
        else { if (z.min_i < alo) alo = z.min_i; if (z.max_i > ahi) ahi = z.max_i; }
    }
    return any && ahi >= alo && (static_cast<uint64_t>(ahi) - static_cast<uint64_t>(alo)) < 262144ULL;
}

bool Codegen::is_inverted_semi() const {
    if (p_.joins.size() != 1 || p_.has_windows || p_.post_join_filter || !p_.probe_filter || p_.has_unnest) return false;
    const auto& j0 = p_.joins[0];
    return j0.join_type == "SEMI" && !j0.post_filter && !j0.perfect_join_range.has_value()
        && j0.build_table && p_.probe_table
        && p_.probe_table->num_rows >= 65536
        && j0.build_table->num_rows > p_.probe_table->num_rows * 2;
}

bool Codegen::is_parallel_join_build(const JoinStep& js) const {
    return !js.perfect_join_range.has_value()
        && js.join_type != "CROSS"
        && js.join_type != "ASOF"
        && js.join_type != "LEFT_ASOF"
        && js.build_table
        && js.build_table->num_rows >= 65536;
}

bool Codegen::join_handled_by_witness(size_t j) const {
    if (!p_.witness.enabled) return false;
    if (static_cast<int32_t>(j) >= p_.witness.first_witness_join) return true;
    for (int32_t cj : p_.witness.count_inner_joins) {
        if (cj == static_cast<int32_t>(j)) return true;
    }
    return false;
}

std::vector<int32_t> Codegen::witness_active_inners() const {
    std::vector<int32_t> out;
    if (!p_.witness.enabled) return out;
    for (int32_t j = 0; j < p_.witness.first_witness_join; ++j) {
        if (!join_handled_by_witness(static_cast<size_t>(j))) out.push_back(j);
    }
    return out;
}

int32_t Codegen::prefetch_target_join() const {
    if (p_.joins.empty() || p_.witness.enabled || is_inverted_semi() || !probe_stream_lz4_cols_.empty()) return -1;
    size_t limit = has_late_build_inverted() ? (p_.joins.size() - 1) : p_.joins.size();
    for (size_t j = 0; j < limit; ++j) {
        const auto& js = p_.joins[j];
        if (is_parallel_join_build(js) && (js.join_type == "INNER" || js.join_type == "SEMI") && js.use_bloom_filter) {
            return static_cast<int32_t>(j);
        }
        if (js.join_type == "INNER" && is_unique_pj(js)) {
            continue;
        }
        return -1;
    }
    return -1;
}

bool Codegen::grace_key_has_varlen() const {
    if (p_.joins.empty()) return false;
    for (WarpType kt : p_.joins[0].key_types) {
        if (is_gs_backed(kt)) return true;
    }
    return false;
}

bool Codegen::use_grace_spill_join() const {
    if (p_.memory_limit_bytes == 0 || p_.joins.empty() || p_.has_windows || p_.witness.enabled ||
        has_late_build_inverted() || is_inverted_semi() || p_.use_sorted_streaming_agg || p_.has_unnest) {
        return false;
    }
    const auto& js = p_.joins[0];
    if (js.join_type != "INNER" && js.join_type != "LEFT" && js.join_type != "SEMI" &&
        js.join_type != "ANTI" && js.join_type != "FULL" && js.join_type != "RIGHT") {
        return false;
    }
    if (js.key_types.empty() || !js.build_semi_checks.empty()) return false;
    for (WarpType kt : js.key_types) {
        if (is_nested(kt)) return false;
    }
    for (size_t j = 1; j < p_.joins.size(); ++j) {
        if (p_.joins[j].join_type == "FULL" || p_.joins[j].join_type == "RIGHT" ||
            p_.joins[j].late_build_inverted) {
            return false;
        }
    }
    if (!js.build_table || js.build_table->num_rows <= 0) return false;
    // Trigger 64-partition Grace spill whenever estimated hash table exceeds 1/8 of memory_limit
    size_t rec_est = 16ULL + js.key_types.size() * 16ULL;
    return static_cast<uint64_t>(js.build_table->num_rows) * rec_est > (p_.memory_limit_bytes / 8ULL);
}

bool Codegen::can_use_prefetch_batch_probe() const {
    if (use_grace_spill_join()) return false;
    if (!p_.probe_table->tombstone_file.empty()) return false;
    return prefetch_target_join() >= 0;
}

bool Codegen::unique_pj_uses_bits(const JoinStep& js) const {
    if (!is_unique_pj(js)) return false;
    uint64_t jspan = static_cast<uint64_t>(js.perfect_join_range->second) - static_cast<uint64_t>(js.perfect_join_range->first) + 1ULL;
    return jspan > 4096ULL;
}

bool Codegen::is_semi_anti_dedup(const JoinStep& js) const {
    if (is_inverted_semi()) return false;
    return (js.join_type == "SEMI" || js.join_type == "ANTI") && !js.post_filter;
}

bool Codegen::is_bitset_only_pj(const JoinStep& js) const {
    return js.perfect_join_range.has_value() && is_semi_anti_dedup(js);
}

bool Codegen::is_unique_pj(const JoinStep& js) const {
    if (!js.perfect_join_range.has_value() || is_semi_anti_dedup(js)) return false;
    if (js.build_keys.size() != 1 || js.build_keys[0]->kind != ExprIR::Kind::ColRef || !js.build_table) return false;
    int32_t ci = js.build_keys[0]->col_index;
    return ci >= 0 && static_cast<size_t>(ci) < js.build_table->columns.size() && js.build_table->columns[static_cast<size_t>(ci)].is_unique;
}

bool Codegen::is_identity_pj(const JoinStep& js) const {
    if (!is_unique_pj(js) || !js.build_table || js.build_table->is_virtual || !js.perfect_join_range.has_value()) return false;
    if (js.build_table->row_group_size <= 0 || (js.build_table->row_group_size % 64LL) != 0LL) return false;
    int32_t ci = js.build_keys[0]->col_index;
    const auto& cm = js.build_table->columns[static_cast<size_t>(ci)];
    if (!cm.is_sorted || !cm.is_unique || cm.has_nulls || !is_integer(cm.dtype)) return false;
    uint64_t jspan = static_cast<uint64_t>(js.perfect_join_range->second) - static_cast<uint64_t>(js.perfect_join_range->first) + 1ULL;
    return jspan == static_cast<uint64_t>(js.build_table->num_rows);
}

bool Codegen::is_unfiltered_identity_pj(const JoinStep& js) const {
    return is_identity_pj(js) && !js.build_filter && js.build_semi_checks.empty() && js.build_table->tombstone_file.empty();
}

bool Codegen::is_single_int_join(const JoinStep& js) const {
    if (js.key_types.size() != 1) return false;
    WarpType kt = js.key_types[0];
    return kt == WarpType::INT32 || kt == WarpType::INT64 || kt == WarpType::DATE32 ||
           kt == WarpType::TIMESTAMP || kt == WarpType::TIMESTAMPTZ || kt == WarpType::TIME ||
           kt == WarpType::DICT_STRING;
}

bool Codegen::witness_ci_is_unique(size_t ci) const {
    if (ci >= p_.witness.count_inner_joins.size()) return false;
    int32_t j_idx = p_.witness.count_inner_joins[ci];
    if (j_idx < 0 || static_cast<size_t>(j_idx) >= p_.joins.size()) return false;
    const auto& js = p_.joins[static_cast<size_t>(j_idx)];
    if (js.build_keys.size() != 1 || js.build_keys[0]->kind != ExprIR::Kind::ColRef || !js.build_table) return false;
    int32_t kci = js.build_keys[0]->col_index;
    return kci >= 0 && static_cast<size_t>(kci) < js.build_table->columns.size() &&
           js.build_table->columns[static_cast<size_t>(kci)].is_unique;
}

bool Codegen::witness_check_is_sorted(size_t w) const {
    if (w >= p_.witness.checks.size()) return false;
    int32_t j_idx = p_.witness.checks[w].join_idx;
    if (j_idx < 0 || static_cast<size_t>(j_idx) >= p_.joins.size()) return false;
    const auto& js = p_.joins[static_cast<size_t>(j_idx)];
    if (js.build_keys.size() != 1 || js.build_keys[0]->kind != ExprIR::Kind::ColRef ||
        js.build_keys[0]->nullable || !js.build_table) return false;
    int32_t kci = js.build_keys[0]->col_index;
    return kci >= 0 && static_cast<size_t>(kci) < js.build_table->columns.size() &&
           js.build_table->columns[static_cast<size_t>(kci)].is_sorted;
}

bool Codegen::witness_val_fits_i32(size_t w) const {
    if (w >= p_.witness.checks.size() || !p_.witness.checks[w].build_val) return false;
    WarpType dt = p_.witness.checks[w].build_val->dtype;
    return dt == WarpType::INT32 || dt == WarpType::DATE32 || dt == WarpType::DICT_STRING;
}

std::vector<Codegen::RgLikeSpec> Codegen::collect_rg_like_masks(
    const ExprIRPtr& filt,
    int32_t slot,
    const std::vector<int32_t>& stream_cols) const {
    std::vector<RgLikeSpec> specs;
    if (!filt || stream_cols.empty()) return specs;
    std::set<std::string> seen;
    auto has_col = [&](int32_t ci) {
        for (int32_t sc : stream_cols) if (sc == ci) return true;
        return false;
    };
    auto walk = [&](auto&& self, const ExprIRPtr& e) -> void {
        if (!e) return;
        if (e->kind == ExprIR::Kind::Like && !e->case_insensitive && e->left &&
            e->left->kind == ExprIR::Kind::ColRef && e->left->table_slot == slot &&
            has_col(e->left->col_index)) {
            const std::string& pat = e->sval;
            if (!pat.contains('_') && pat.size() >= 3 && pat.front() == '%' && pat.back() == '%') {
                std::vector<std::string> segs;
                size_t sp = 0;
                while (sp < pat.size()) {
                    while (sp < pat.size() && pat[sp] == '%') ++sp;
                    size_t st = sp;
                    while (sp < pat.size() && pat[sp] != '%') ++sp;
                    if (sp > st) segs.push_back(pat.substr(st, sp - st));
                }
                if (segs.size() == 1 || segs.size() == 2) {
                    std::string s2 = (segs.size() == 2) ? segs[1] : "";
                    std::string mkey = std::to_string(slot) + ":" + std::to_string(e->left->col_index) + ":" + segs[0] + "\x1f" + s2;
                    if (seen.insert(mkey).second) {
                        RgLikeSpec spc;
                        spc.slot = slot;
                        spc.col_index = e->left->col_index;
                        spc.s1 = segs[0];
                        spc.s2 = s2;
                        spc.var_name = "_rlm_" + std::to_string(slot) + "_" + std::to_string(specs.size());
                        specs.push_back(std::move(spc));
                    }
                }
            }
            return;
        }
        self(self, e->left);
        self(self, e->right);
        for (const auto& a : e->args) self(self, a);
        for (const auto& w : e->whens) { self(self, w.first); self(self, w.second); }
    };
    walk(walk, filt);
    return specs;
}

void Codegen::emit_hoist_join_views(const std::string& ind) {
    if (is_inverted_semi()) return;
    for (size_t j = 0; j < p_.joins.size(); ++j) {
        if (j == 0 && use_grace_spill_join()) continue;
        if (join_handled_by_witness(j)) continue;
        const auto& js = p_.joins[j];
        if (js.late_build_inverted) continue;
        if (js.join_type == "CROSS" || js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") continue;
        if (js.perfect_join_range.has_value()) {
            out_ << ind << "[[maybe_unused]] const auto _jv_" << j << " = jht_" << j << ".view();\n";
        }
    }
}

void Codegen::emit_witness_structs() {
    if (!p_.witness.enabled) return;
    auto active_in = witness_active_inners();
    size_t nc = p_.witness.count_inner_joins.size();
    size_t nw = p_.witness.checks.size();
    bool all_sorted = true;
    for (size_t w = 0; w < nw; ++w) {
        if (!witness_check_is_sorted(w)) all_sorted = false;
    }
    bool all_zero_init = all_sorted;
    for (size_t ci = 0; ci < nc; ++ci) {
        if (!witness_ci_is_unique(ci)) all_zero_init = false;
    }
    out_ << "struct WitnessCandRow {\n"
         << "    int64_t ckey = 0;\n";
    for (size_t w = 0; w < nw; ++w) {
        out_ << "    int64_t pv_" << w << " = 0;\n";
    }
    out_ << "    int32_t r0 = 0;\n";
    for (int32_t ij : active_in) {
        out_ << "    int32_t r_" << (ij + 1) << " = -1;\n";
    }
    out_ << "};\n"
         << "struct WitnessCandMap {\n"
         << "    static constexpr size_t kParts = 64;\n"
         << "    struct Entry {\n"
         << "        int64_t key = 0;\n";
    for (size_t w = 0; w < nw; ++w) {
        if (witness_check_is_sorted(w)) {
            if (witness_val_fits_i32(w)) {
                out_ << "        int32_t wmin_" << w << " = 0;\n"
                     << "        int32_t wmax_" << w << " = 0;\n";
            } else {
                out_ << "        int64_t wmin_" << w << " = 0;\n"
                     << "        int64_t wmax_" << w << " = 0;\n";
            }
        } else {
            out_ << "        WarpAtomic<int64_t> wmin_" << w << "{INT64_MAX};\n"
                 << "        WarpAtomic<int64_t> wmax_" << w << "{INT64_MIN};\n";
        }
    }
    for (size_t ci = 0; ci < nc; ++ci) {
        if (!witness_ci_is_unique(ci)) {
            out_ << "        WarpAtomic<uint32_t> icnt_" << ci << "{0};\n";
        }
    }
    for (size_t w = 0; w < nw; ++w) {
        if (!witness_check_is_sorted(w)) {
            out_ << "        WarpAtomic<uint32_t> wseen_" << w << "{0};\n";
        }
    }
    out_ << "        uint8_t occ = 0;\n";
    for (size_t ci = 0; ci < nc; ++ci) {
        if (witness_ci_is_unique(ci)) {
            out_ << "        uint8_t icnt_" << ci << " = 0;\n";
        }
    }
    for (size_t w = 0; w < nw; ++w) {
        if (witness_check_is_sorted(w)) {
            out_ << "        uint8_t wseen_" << w << " = 0;\n";
        }
    }
    out_ << "    };\n"
         << "    struct alignas(64) Part {\n"
         << "        Entry* entries = nullptr;\n"
         << "        const uint64_t* bl_ptr = nullptr;\n"
         << "        size_t mask = 0, bloom_mask = 0;\n"
         << "        WarpVec<uint64_t> bloom;\n";
    if (all_zero_init) {
        out_ << "        ~Part() { warp_free(entries); }\n"
             << "        void init(size_t est) {\n"
             << "            warp_free(entries); entries = nullptr;\n"
             << "            if (est == 0) { entries = static_cast<Entry*>(warp_calloc(1, sizeof(Entry))); mask = 0; bloom.assign(1, 0ULL); bl_ptr = bloom.data(); bloom_mask = 0; return; }\n"
             << "            size_t cap = 64; while (cap < est * 2 + 64) cap <<= 1;\n"
             << "            entries = static_cast<Entry*>(warp_calloc(cap, sizeof(Entry))); mask = cap - 1;\n"
             << "            size_t bw = 64; while (bw * 64 < est * 12 + 1024) bw <<= 1;\n"
             << "            bloom.assign(bw, 0ULL); bl_ptr = bloom.data(); bloom_mask = bw - 1;\n"
             << "        }\n";
    } else {
        out_ << "        ~Part() { warp_free(entries); }\n"
             << "        void init(size_t est) {\n"
             << "            warp_free(entries); entries = nullptr;\n"
             << "            if (est == 0) { entries = static_cast<Entry*>(warp_malloc(sizeof(Entry))); new (entries) Entry(); mask = 0; bloom.assign(1, 0ULL); bl_ptr = bloom.data(); bloom_mask = 0; return; }\n"
             << "            size_t cap = 64; while (cap < est * 2 + 64) cap <<= 1;\n"
             << "            entries = static_cast<Entry*>(warp_malloc(cap * sizeof(Entry))); for (size_t _ei = 0; _ei < cap; ++_ei) new (entries + _ei) Entry(); mask = cap - 1;\n"
             << "            size_t bw = 64; while (bw * 64 < est * 12 + 1024) bw <<= 1;\n"
             << "            bloom.assign(bw, 0ULL); bl_ptr = bloom.data(); bloom_mask = bw - 1;\n"
             << "        }\n";
    }
    out_ << "        inline void insert_key(int64_t k, uint64_t h) {\n"
         << "            uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
         << "            bloom[w] |= m;\n"
         << "            size_t idx = h & mask;\n"
         << "            while (true) {\n"
         << "                if (!entries[idx].occ) [[likely]] { entries[idx].occ = 1; entries[idx].key = k; return; }\n"
         << "                if (entries[idx].key == k) return;\n"
         << "                idx = (idx + 1) & mask;\n"
         << "            }\n"
         << "        }\n"
         << "        inline int bloom_may(uint64_t h) const {\n"
         << "            uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
         << "            return ((bl_ptr[w] & m) == m) ? 1 : 0;\n"
         << "        }\n"
         << "        inline Entry* find_no_bloom(int64_t k, uint64_t h) const {\n"
         << "            Entry* __restrict ep = entries;\n"
         << "            size_t idx = h & mask;\n"
         << "            while (ep[idx].occ) {\n"
         << "                if (ep[idx].key == k) [[likely]] return &ep[idx];\n"
         << "                idx = (idx + 1) & mask;\n"
         << "            }\n"
         << "            return nullptr;\n"
         << "        }\n"
         << "    };\n"
         << "    Part parts[kParts];\n";
    if (!all_sorted) {
        out_ << "    static inline void atomic_min(WarpAtomic<int64_t>& a, int64_t v) {\n"
             << "        int64_t c = a.load(WARP_MO_RELAXED);\n"
             << "        while (v < c && !a.compare_exchange_weak(c, v, WARP_MO_RELAXED)) {}\n"
             << "    }\n"
             << "    static inline void atomic_max(WarpAtomic<int64_t>& a, int64_t v) {\n"
             << "        int64_t c = a.load(WARP_MO_RELAXED);\n"
             << "        while (v > c && !a.compare_exchange_weak(c, v, WARP_MO_RELAXED)) {}\n"
             << "    }\n";
    }
    out_ << "};\n\n";
}

std::vector<int32_t> Codegen::late_payload_slots() const {
    std::vector<int32_t> out;
    if (!has_late_build_inverted()) return out;
    size_t lj = p_.joins.size() - 1;
    const auto& ljs = p_.joins[lj];
    std::set<int32_t> used;
    auto scan = [&](auto&& self, const ExprIRPtr& e) -> void {
        if (!e) return;
        if (e->kind == ExprIR::Kind::ColRef) {
            if (e->table_slot >= 0 && e->table_slot <= static_cast<int32_t>(lj)) used.insert(e->table_slot);
            return;
        }
        self(self, e->left);
        self(self, e->right);
        for (const auto& a : e->args) self(self, a);
        for (const auto& w : e->whens) { self(self, w.first); self(self, w.second); }
    };
    scan(scan, ljs.post_filter);
    scan(scan, p_.post_join_filter);
    for (const auto& gk : p_.group_keys) scan(scan, std::get<1>(gk));
    for (const auto& ag : p_.aggregates) scan(scan, ag.arg);
    for (const auto& oc : p_.outputs) scan(scan, oc.expr);
    for (int32_t fds : p_.fd_tracked_slots) {
        if (fds >= 0 && fds <= static_cast<int32_t>(lj)) used.insert(fds);
    }
    out.assign(used.begin(), used.end());
    return out;
}

void Codegen::emit_late_build_structs() {
    if (!has_late_build_inverted()) return;
    size_t lj = p_.joins.size() - 1;
    std::string ktype = cpp_type_name(p_.joins[lj].key_types[0]);
    auto pslots = late_payload_slots();
    out_ << "struct LateProbeTuple {\n"
         << "    " << ktype << " jkey = 0;\n";
    for (int32_t s : pslots) {
        if (s == 0) out_ << "    int32_t r0 = 0;\n";
        else out_ << "    int32_t r_" << s << " = -1;\n";
    }
    out_ << "};\n"
         << "struct LateProbeHashTable {\n"
         << "    static constexpr size_t kJParts = 64;\n"
         << "    struct Bucket { " << ktype << " key = 0; uint32_t head1 = 0; };\n"
         << "    struct alignas(64) Part {\n"
         << "        WarpVec<Bucket> buckets;\n"
         << "        WarpVec<LateProbeTuple> tuples;\n"
         << "        WarpVec<int32_t> next_node;\n"
         << "        WarpVec<uint64_t> bloom;\n"
         << "        const Bucket* b_ptr = nullptr;\n"
         << "        const LateProbeTuple* t_ptr = nullptr;\n"
         << "        const int32_t* n_ptr = nullptr;\n"
         << "        const uint64_t* bl_ptr = nullptr;\n"
         << "        size_t mask = 0, bloom_mask = 0;\n"
         << "        void finalize_ptrs() { b_ptr = buckets.data(); t_ptr = tuples.data(); n_ptr = next_node.data(); bl_ptr = bloom.data(); }\n"
         << "        void init(size_t est_rows) {\n"
         << "            tuples.clear(); next_node.clear();\n"
         << "            if (est_rows == 0) { buckets.assign(1, Bucket{}); mask = 0; bloom.assign(1, 0ULL); bloom_mask = 0; finalize_ptrs(); return; }\n"
         << "            size_t cap = 64; while (cap < est_rows + (est_rows >> 1) + 64) cap <<= 1;\n"
         << "            buckets.resize(cap); warp_memset(buckets.data(), 0, cap * sizeof(Bucket)); mask = cap - 1; tuples.reserve(est_rows); next_node.reserve(est_rows);\n"
         << "            size_t bw = 64; while (bw * 64 < est_rows * 12 + 1024) bw <<= 1;\n"
         << "            bloom.resize(bw); warp_memset(bloom.data(), 0, bw * sizeof(uint64_t)); bloom_mask = bw - 1; finalize_ptrs();\n"
         << "        }\n"
         << "        inline void insert(const LateProbeTuple& t, uint64_t h) {\n"
         << "            uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
         << "            bloom[w] |= m;\n"
         << "            size_t idx = h & mask;\n"
         << "            while (true) {\n"
         << "                if (!buckets[idx].head1) {\n"
         << "                    int32_t node = static_cast<int32_t>(tuples.size());\n"
         << "                    tuples.push_back(t); next_node.push_back(-1);\n"
         << "                    buckets[idx].key = t.jkey; buckets[idx].head1 = static_cast<uint32_t>(node + 1);\n"
         << "                    return;\n"
         << "                }\n"
         << "                if (buckets[idx].key == t.jkey) {\n"
         << "                    int32_t node = static_cast<int32_t>(tuples.size());\n"
         << "                    tuples.push_back(t); next_node.push_back(static_cast<int32_t>(buckets[idx].head1 - 1U));\n"
         << "                    buckets[idx].head1 = static_cast<uint32_t>(node + 1);\n"
         << "                    return;\n"
         << "                }\n"
         << "                idx = (idx + 1) & mask;\n"
         << "            }\n"
         << "        }\n"
         << "        inline int bloom_may_contain(uint64_t h) const {\n"
         << "            uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
         << "            return ((bl_ptr[w] & m) == m) ? 1 : 0;\n"
         << "        }\n"
         << "        inline int32_t find_head_no_bloom(" << ktype << " k, uint64_t h) const {\n"
         << "            const Bucket* __restrict bp = b_ptr;\n"
         << "            size_t idx = h & mask;\n"
         << "            while (bp[idx].head1) {\n"
         << "                if (bp[idx].key == k) [[likely]] return static_cast<int32_t>(bp[idx].head1 - 1U);\n"
         << "                idx = (idx + 1) & mask;\n"
         << "            }\n"
         << "            return -1;\n"
         << "        }\n"
         << "    };\n"
         << "    Part parts[kJParts];\n"
         << "};\n\n";
}

void Codegen::emit_join_structs() {
    emit_witness_structs();
    emit_late_build_structs();
    if (use_grace_spill_join()) {
        const auto& js = p_.joins[0];
        bool varlen_k = grace_key_has_varlen();
        out_ << "struct GraceKey {\n";
        for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
            out_ << "    " << cpp_type_name(js.key_types[ki]) << " k" << ki << "{};\n";
        }
        out_ << "    bool operator==(const GraceKey& o) const { return ";
        for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
            if (ki) out_ << " && ";
            out_ << eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), js.key_types[ki]);
        }
        out_ << "; }\n};\n";
        out_ << "static inline uint64_t grace_hash_key(const GraceKey& g, uint64_t salt = 0ULL) {\n"
             << "    uint64_t h = 0x9e3779b97f4a7c15ULL ^ salt;\n";
        for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
            emit_hash_field(out_, "g.k" + std::to_string(ki), js.key_types[ki], "gk_" + std::to_string(ki));
        }
        out_ << "    return h ? h : 1ULL;\n}\n";
        out_ << "struct GraceRec { GraceKey key{}; int32_t row_id = -1; uint8_t is_null = 0; };\n";
        if (varlen_k) {
            out_ << "static inline bool grace_write_rec(WarpSpillWriter& w, const GraceRec& r) {\n"
                 << "    if (!w.write_pod(r.row_id) || !w.write_pod(r.is_null)) return false;\n"
                 << "    if (!r.is_null) {\n";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                emit_spill_write_val(out_, "w", "r.key.k" + std::to_string(ki), js.key_types[ki], "        ");
            }
            out_ << "    }\n    return true;\n}\n";
            out_ << "static inline bool grace_read_rec(WarpSpillReader& rd, GraceRec& r, GSArena* arena = nullptr) {\n"
                 << "    r = GraceRec{};\n"
                 << "    if (!rd.read_pod(r.row_id) || !rd.read_pod(r.is_null)) return false;\n"
                 << "    if (!r.is_null) {\n";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                if (is_gs_backed(js.key_types[ki])) {
                    out_ << "        if (!warp_spill_read_gs(rd, r.key.k" << ki << ", arena)) return false;\n";
                } else {
                    emit_spill_read_val(out_, "rd", "r.key.k" + std::to_string(ki), js.key_types[ki], "        ");
                }
            }
            out_ << "    }\n    return true;\n}\n";
        }
    }
    for (size_t j = 0; j < p_.joins.size(); ++j) {
        if (j == 0 && use_grace_spill_join()) continue;
        if (join_handled_by_witness(j)) continue;
        const auto& js = p_.joins[j];
        if (js.late_build_inverted) continue;
        std::string jid = std::to_string(j);
        if (js.join_type == "CROSS") continue;

        if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
            std::string asof_ct = cpp_type_name(js.asof_type);
            out_ << "struct AsofEntry_" << jid << " { " << asof_ct << " ts; int32_t row_id; };\n";
            int64_t alo = 0, ahi = 0;
            bool dense_asof = is_dense_asof(js, alo, ahi);
            if (!js.key_types.empty() && !dense_asof) {
                out_ << "struct JoinKey_" << jid << " {\n";
                for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                    out_ << "    " << cpp_type_name(js.key_types[ki]) << " k" << ki << "{};\n";
                }
                out_ << "    bool operator==(const JoinKey_" << jid << "& o) const { return ";
                for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                    if (ki) out_ << " && ";
                    out_ << eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), js.key_types[ki]);
                }
                out_ << "; }\n};\n";
                out_ << "static inline uint64_t hash_join_key_" << jid << "(const JoinKey_" << jid << "& g) {\n    uint64_t h = 0x9e3779b97f4a7c15ULL;\n";
                for (size_t ki = 0; ki < js.key_types.size(); ++ki) emit_hash_field(out_, "g.k" + std::to_string(ki), js.key_types[ki], jid + "_" + std::to_string(ki));
                out_ << "    return h ? h : 1ULL;\n}\n";
            }
            if (dense_asof) {
                uint64_t aspan = static_cast<uint64_t>(ahi) - static_cast<uint64_t>(alo) + 1ULL;
                out_ << "static constexpr int64_t kAsofLo_" << jid << " = " << cpp_i64_lit(alo) << ";\n";
                out_ << "static constexpr uint64_t kAsofSpan_" << jid << " = " << aspan << "ULL;\n";
                out_ << "struct AsofTable_" << jid << " {\n"
                     << "    static constexpr bool kDense = true;\n"
                     << "    WarpVec<uint32_t> offsets;\n"
                     << "    WarpVec<AsofEntry_" << jid << "> entries;\n"
                     << "    void finalize(unsigned nthreads) {\n"
                     << "        WarpAtomic<size_t> next_b{0};\n"
                     << "        auto sw = [&](unsigned) {\n"
                     << "            for (;;) {\n"
                     << "                size_t b = next_b.fetch_add(1, WARP_MO_RELAXED);\n"
                     << "                if (b >= kAsofSpan_" << jid << ") break;\n"
                     << "                uint32_t lo = offsets[b], hi = offsets[b + 1];\n"
                     << "                if (hi - lo > 1) {\n"
                     << "                    auto* p0 = entries.data() + lo;\n"
                     << "                    auto* p1 = entries.data() + hi;\n"
                     << "                    auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return " << lt_expr("a.ts", "b.ts", js.asof_type) << "; };\n"
                     << "                    if (!warp_is_sorted(p0, p1, cmp)) warp_sort(p0, p1, cmp);\n"
                     << "                }\n"
                     << "            }\n"
                     << "        };\n"
                     << "        warp_parallel(nthreads, sw);\n"
                     << "    }\n"
                     << "    inline int32_t find_match(int64_t key, " << asof_ct << " pts) const {\n"
                     << "        uint64_t u = static_cast<uint64_t>(key) - static_cast<uint64_t>(kAsofLo_" << jid << ");\n"
                     << "        if (u >= kAsofSpan_" << jid << ") return -1;\n"
                     << "        uint32_t lo = offsets[u], hi = offsets[u + 1];\n"
                     << "        if (lo == hi) return -1;\n"
                     << "        return bsearch_slice(entries.data() + lo, hi - lo, pts);\n"
                     << "    }\n";
            } else if (js.key_types.empty()) {
                out_ << "struct AsofTable_" << jid << " {\n"
                     << "    static constexpr bool kDense = false;\n"
                     << "    static constexpr bool kNoKey = true;\n"
                     << "    WarpVec<AsofEntry_" << jid << "> all;\n"
                     << "    void init(size_t est) { all.reserve(est); }\n"
                     << "    inline void insert(" << asof_ct << " ts, int32_t row_id) { all.push_back({ts, row_id}); }\n"
                     << "    void finalize(unsigned) {\n"
                     << "        auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return " << lt_expr("a.ts", "b.ts", js.asof_type) << "; };\n"
                     << "        if (!warp_is_sorted(all.begin(), all.end(), cmp)) warp_sort(all.begin(), all.end(), cmp);\n"
                     << "    }\n"
                     << "    inline int32_t find_match(" << asof_ct << " pts) const {\n"
                     << "        if (all.empty()) return -1;\n"
                     << "        return bsearch_slice(all.data(), all.size(), pts);\n"
                     << "    }\n";
            } else {
                out_ << "struct AsofTable_" << jid << " {\n"
                     << "    static constexpr bool kDense = false;\n"
                     << "    struct Slot { uint64_t hash = 0; JoinKey_" << jid << " key{}; int32_t bid = -1; };\n"
                     << "    WarpVec<Slot> slots;\n"
                     << "    WarpVec<WarpVec<AsofEntry_" << jid << ">> buckets;\n"
                     << "    size_t mask = 0, count = 0;\n"
                     << "    void init(size_t est) { size_t c = 64; while (c < est + 64) c <<= 1; slots.resize(c); mask = c - 1; }\n"
                     << "    __attribute__((noinline)) void grow() {\n"
                     << "        size_t nc = slots.size() * 2; WarpVec<Slot> ns(nc); size_t nm = nc - 1;\n"
                     << "        for (auto& s : slots) { if (!s.hash) continue; size_t i = s.hash & nm; while (ns[i].hash) i = (i + 1) & nm; ns[i] = s; }\n"
                     << "        slots.swap(ns); mask = nm;\n"
                     << "    }\n"
                     << "    inline void insert(const JoinKey_" << jid << "& k, uint64_t h, " << asof_ct << " ts, int32_t row_id) {\n"
                     << "        if ((count + 1) * 10 >= slots.size() * 7) grow();\n"
                     << "        size_t idx = h & mask;\n"
                     << "        while (true) {\n"
                     << "            if (!slots[idx].hash) {\n"
                     << "                slots[idx].hash = h; slots[idx].key = k; slots[idx].bid = static_cast<int32_t>(buckets.size()); ++count;\n"
                     << "                buckets.emplace_back(); buckets.back().push_back({ts, row_id}); return;\n"
                     << "            }\n"
                     << "            if (slots[idx].hash == h && slots[idx].key == k) { buckets[slots[idx].bid].push_back({ts, row_id}); return; }\n"
                     << "            idx = (idx + 1) & mask;\n"
                     << "        }\n"
                     << "    }\n"
                     << "    void finalize(unsigned nthreads) {\n"
                     << "        WarpAtomic<size_t> next_b{0};\n"
                     << "        auto sw = [&](unsigned) {\n"
                     << "            for (;;) {\n"
                     << "                size_t b = next_b.fetch_add(1, WARP_MO_RELAXED);\n"
                     << "                if (b >= buckets.size()) break;\n"
                     << "                auto& v = buckets[b];\n"
                     << "                if (v.size() > 1) {\n"
                     << "                    auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return " << lt_expr("a.ts", "b.ts", js.asof_type) << "; };\n"
                     << "                    if (!warp_is_sorted(v.begin(), v.end(), cmp)) warp_sort(v.begin(), v.end(), cmp);\n"
                     << "                }\n"
                     << "            }\n"
                     << "        };\n"
                     << "        warp_parallel(nthreads, sw);\n"
                     << "    }\n"
                     << "    inline int32_t find_match(const JoinKey_" << jid << "& k, uint64_t h, " << asof_ct << " pts) const {\n"
                     << "        size_t idx = h & mask;\n"
                     << "        while (slots[idx].hash) {\n"
                     << "            if (slots[idx].hash == h && slots[idx].key == k) { const auto& v = buckets[slots[idx].bid]; return bsearch_slice(v.data(), v.size(), pts); }\n"
                     << "            idx = (idx + 1) & mask;\n"
                     << "        }\n"
                     << "        return -1;\n"
                     << "    }\n";
            }
            // Shared binary search helper matching DuckDB ASOF semantics:
            //   >= : largest build_ts <= probe_ts  (upper_bound - 1)
            //   >  : largest build_ts <  probe_ts  (lower_bound - 1)
            //   <= : smallest build_ts >= probe_ts (lower_bound)
            //   <  : smallest build_ts >  probe_ts (upper_bound)
            out_ << "    static inline int32_t bsearch_slice(const AsofEntry_" << jid << "* v, size_t n, " << asof_ct << " pts) {\n"
                 << "        size_t lo = 0, hi = n;\n";
            if (js.asof_op == ">=" || js.asof_op == "<") {
                // upper_bound: first index with v[m].ts > pts
                out_ << "        while (lo < hi) { size_t m = lo + ((hi - lo) >> 1); if (v[m].ts <= pts) lo = m + 1; else hi = m; }\n";
                if (js.asof_op == ">=") out_ << "        return (lo == 0) ? -1 : v[lo - 1].row_id;\n";
                else out_ << "        return (lo >= n) ? -1 : v[lo].row_id;\n";
            } else {
                // lower_bound: first index with v[m].ts >= pts
                out_ << "        while (lo < hi) { size_t m = lo + ((hi - lo) >> 1); if (v[m].ts < pts) lo = m + 1; else hi = m; }\n";
                if (js.asof_op == ">") out_ << "        return (lo == 0) ? -1 : v[lo - 1].row_id;\n";
                else out_ << "        return (lo >= n) ? -1 : v[lo].row_id;\n";
            }
            out_ << "    }\n};\n\n";
            continue;
        }

        if (js.perfect_join_range.has_value()) {
            int64_t jlo = js.perfect_join_range->first;
            uint64_t jspan = static_cast<uint64_t>(js.perfect_join_range->second) - static_cast<uint64_t>(jlo) + 1ULL;
            out_ << "static constexpr int64_t kJoinLo_" << jid << " = " << cpp_i64_lit(jlo) << ";\n";
            out_ << "static constexpr uint64_t kJoinSpan_" << jid << " = " << jspan << "ULL;\n";
            if (is_bitset_only_pj(js)) {
                out_ << "struct PerfectJoinTable_" << jid << " {\n"
                     << "    WarpVec<uint64_t> bits;\n"
                     << "    struct View {\n"
                     << "        const uint64_t* __restrict bp;\n"
                     << "        inline int bit_contains(uint64_t u) const {\n"
                     << "            if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "            return static_cast<int>((bp[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "        }\n"
                     << "    };\n"
                     << "    inline View view() const { return {bits.data()}; }\n"
                     << "    inline int bit_contains(uint64_t u) const {\n"
                     << "        if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "        return static_cast<int>((bits[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "    }\n"
                     << "    inline bool contains_key(int64_t key) const {\n"
                     << "        return bit_contains(static_cast<uint64_t>(key) - static_cast<uint64_t>(kJoinLo_" << jid << ")) != 0;\n"
                     << "    }\n"
                     << "};\n\n";
            } else if (is_unfiltered_identity_pj(js)) {
                out_ << "struct PerfectJoinTable_" << jid << " {\n"
                     << "    struct View {\n"
                     << "        inline int bit_contains(uint64_t u) const { return (u < kJoinSpan_" << jid << ") ? 1 : 0; }\n"
                     << "        inline int32_t find_row(uint64_t u) const { return (u < kJoinSpan_" << jid << ") ? static_cast<int32_t>(u) : -1; }\n"
                     << "    };\n"
                     << "    inline View view() const { return {}; }\n"
                     << "    inline int bit_contains(uint64_t u) const { return (u < kJoinSpan_" << jid << ") ? 1 : 0; }\n"
                     << "    inline int32_t find_row(uint64_t u) const { return (u < kJoinSpan_" << jid << ") ? static_cast<int32_t>(u) : -1; }\n"
                     << "    inline bool contains_key(int64_t key) const { return bit_contains(static_cast<uint64_t>(key) - static_cast<uint64_t>(kJoinLo_" << jid << ")) != 0; }\n"
                     << "};\n\n";
            } else if (is_identity_pj(js)) {
                out_ << "struct PerfectJoinTable_" << jid << " {\n"
                     << "    WarpVec<uint64_t> bits;\n"
                     << "    struct View {\n"
                     << "        const uint64_t* __restrict bp;\n"
                     << "        inline int bit_contains(uint64_t u) const {\n"
                     << "            if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "            return static_cast<int>((bp[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "        }\n"
                     << "        inline int32_t find_row(uint64_t u) const {\n"
                     << "            if (u >= kJoinSpan_" << jid << ") [[unlikely]] return -1;\n"
                     << "            return ((bp[u >> 6] >> (u & 63)) & 1ULL) ? static_cast<int32_t>(u) : -1;\n"
                     << "        }\n"
                     << "    };\n"
                     << "    inline View view() const { return {bits.data()}; }\n"
                     << "    inline int bit_contains(uint64_t u) const {\n"
                     << "        if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "        return static_cast<int>((bits[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "    }\n"
                     << "    inline int32_t find_row(uint64_t u) const {\n"
                     << "        if (u >= kJoinSpan_" << jid << ") [[unlikely]] return -1;\n"
                     << "        return ((bits[u >> 6] >> (u & 63)) & 1ULL) ? static_cast<int32_t>(u) : -1;\n"
                     << "    }\n"
                     << "    inline bool contains_key(int64_t key) const {\n"
                     << "        return bit_contains(static_cast<uint64_t>(key) - static_cast<uint64_t>(kJoinLo_" << jid << ")) != 0;\n"
                     << "    }\n"
                     << "};\n\n";
            } else if (is_unique_pj(js)) {
                bool ubits = unique_pj_uses_bits(js);
                out_ << "struct PerfectJoinTable_" << jid << " {\n";
                if (ubits) out_ << "    WarpVec<uint64_t> bits;\n";
                out_ << "    WarpVec<int32_t> row_id;\n"
                     << "    struct View {\n";
                if (ubits) out_ << "        const uint64_t* __restrict bp;\n";
                out_ << "        const int32_t* __restrict rp;\n"
                     << "        inline int bit_contains(uint64_t u) const {\n";
                if (ubits) {
                    out_ << "            if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                         << "            return static_cast<int>((bp[u >> 6] >> (u & 63)) & 1ULL);\n";
                } else {
                    out_ << "            return (u < kJoinSpan_" << jid << " && rp[u] >= 0) ? 1 : 0;\n";
                }
                out_ << "        }\n"
                     << "        inline int32_t find_row(uint64_t u) const {\n";
                if (ubits) {
                    out_ << "            if (!bit_contains(u)) return -1;\n"
                         << "            return rp[u];\n";
                } else {
                    out_ << "            return (u < kJoinSpan_" << jid << ") ? rp[u] : -1;\n";
                }
                out_ << "        }\n"
                     << "    };\n"
                     << "    inline View view() const { return {" << (ubits ? "bits.data(), " : "") << "row_id.data()}; }\n"
                     << "    inline int bit_contains(uint64_t u) const {\n";
                if (ubits) {
                    out_ << "        if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                         << "        return static_cast<int>((bits[u >> 6] >> (u & 63)) & 1ULL);\n";
                } else {
                    out_ << "        return (u < kJoinSpan_" << jid << " && row_id[u] >= 0) ? 1 : 0;\n";
                }
                out_ << "    }\n"
                     << "    inline int32_t find_row(uint64_t u) const {\n";
                if (ubits) {
                    out_ << "        if (!bit_contains(u)) return -1;\n"
                         << "        return row_id[u];\n";
                } else {
                    out_ << "        return (u < kJoinSpan_" << jid << ") ? row_id[u] : -1;\n";
                }
                out_ << "    }\n"
                     << "    inline bool contains_key(int64_t key) const {\n"
                     << "        return bit_contains(static_cast<uint64_t>(key) - static_cast<uint64_t>(kJoinLo_" << jid << ")) != 0;\n"
                     << "    }\n"
                     << "};\n\n";
            } else {
                out_ << "struct PerfectJoinTable_" << jid << " {\n"
                     << "    WarpVec<uint64_t> bits;\n"
                     << "    WarpVec<uint32_t> offsets;\n"
                     << "    WarpVec<int32_t> row_ids;\n"
                     << "    struct View {\n"
                     << "        const uint64_t* __restrict bp;\n"
                     << "        const uint32_t* __restrict offsets;\n"
                     << "        const int32_t* __restrict row_ids;\n"
                     << "        inline int bit_contains(uint64_t u) const {\n"
                     << "            if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "            return static_cast<int>((bp[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "        }\n"
                     << "    };\n"
                     << "    inline View view() const { return {bits.data(), offsets.data(), row_ids.data()}; }\n"
                     << "    inline int bit_contains(uint64_t u) const {\n"
                     << "        if (u >= kJoinSpan_" << jid << ") [[unlikely]] return 0;\n"
                     << "        return static_cast<int>((bits[u >> 6] >> (u & 63)) & 1ULL);\n"
                     << "    }\n"
                     << "    inline bool contains_key(int64_t key) const {\n"
                     << "        return bit_contains(static_cast<uint64_t>(key) - static_cast<uint64_t>(kJoinLo_" << jid << ")) != 0;\n"
                     << "    }\n"
                     << "};\n\n";
            }
            continue;
        }

        // General Hash Join table with Bloom filter (64-partition parallel build for >= 64K build tables)
        bool single_int = is_single_int_join(js);
        out_ << "struct JoinKey_" << jid << " {\n";
        if (single_int) {
            out_ << "    " << cpp_type_name(js.key_types[0]) << " k0;\n"
                 << "    bool operator==(const JoinKey_" << jid << "& o) const { return k0 == o.k0; }\n};\n"
                 << "static inline uint64_t hash_join_key_" << jid << "(const JoinKey_" << jid << "& g) {\n"
                 << "    return warp_mix_i64_raw(static_cast<uint64_t>(g.k0));\n}\n";
        } else {
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                out_ << "    " << cpp_type_name(js.key_types[ki]) << " k" << ki << "{};\n";
            }
            out_ << "    bool operator==(const JoinKey_" << jid << "& o) const { return ";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                if (ki) out_ << " && ";
                out_ << eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), js.key_types[ki]);
            }
            out_ << "; }\n};\n";
            out_ << "static inline uint64_t hash_join_key_" << jid << "(const JoinKey_" << jid << "& g) {\n    uint64_t h = 0x9e3779b97f4a7c15ULL;\n";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) emit_hash_field(out_, "g.k" + std::to_string(ki), js.key_types[ki], jid + "_" + std::to_string(ki));
            out_ << "    return h ? h : 1ULL;\n}\n";
        }
        bool dedup = is_semi_anti_dedup(js);
        bool inv_s = (j == 0 && is_inverted_semi());
        std::string bkt_decl = single_int
            ? ("struct Bucket { " + std::string(cpp_type_name(js.key_types[0])) + " key = 0; uint32_t head1 = 0; };")
            : ("struct Bucket { uint64_t hash = 0; JoinKey_" + jid + " key{}; uint32_t head1 = 0; };");
        auto emit_jht_methods = [&](const std::string& pind) {
            out_ << pind << "inline void insert(const JoinKey_" << jid << "& k, uint64_t h, int32_t row_id) {\n"
                 << pind << "    if (use_bloom) { uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63)); bloom[w] |= m; }\n"
                 << pind << "    size_t idx = h & mask;\n"
                 << pind << "    while (true) {\n";
            if (single_int) {
                out_ << pind << "        if (!buckets[idx].head1) {\n"
                     << pind << "            int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(-1);\n"
                     << pind << "            buckets[idx].key = k.k0; buckets[idx].head1 = static_cast<uint32_t>(node + 1); return;\n"
                     << pind << "        }\n"
                     << pind << "        if (buckets[idx].key == k.k0) {\n"
                     << (dedup ? (pind + "            return;\n")
                               : (pind + "            int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(static_cast<int32_t>(buckets[idx].head1 - 1U)); buckets[idx].head1 = static_cast<uint32_t>(node + 1); return;\n"))
                     << pind << "        }\n";
            } else {
                out_ << pind << "        if (!buckets[idx].hash) {\n"
                     << pind << "            int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(-1);\n"
                     << pind << "            buckets[idx].hash = h; buckets[idx].key = k; buckets[idx].head1 = static_cast<uint32_t>(node + 1); return;\n"
                     << pind << "        }\n"
                     << pind << "        if (buckets[idx].hash == h && buckets[idx].key == k) {\n"
                     << (dedup ? (pind + "            return;\n")
                               : (pind + "            int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(static_cast<int32_t>(buckets[idx].head1 - 1U)); buckets[idx].head1 = static_cast<uint32_t>(node + 1); return;\n"))
                     << pind << "        }\n";
            }
            out_ << pind << "        idx = (idx + 1) & mask;\n"
                 << pind << "    }\n"
                 << pind << "}\n"
                 << pind << "inline int bloom_may_contain_on(uint64_t h) const {\n"
                 << pind << "    uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
                 << pind << "    return ((bl_ptr[w] & m) == m) ? 1 : 0;\n"
                 << pind << "}\n"
                 << pind << "inline int bloom_may_contain(uint64_t h) const {\n"
                 << pind << "    if (!use_bloom) [[unlikely]] return 1;\n"
                 << pind << "    return bloom_may_contain_on(h);\n"
                 << pind << "}\n"
                 << pind << "inline int32_t find_head_no_bloom(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                 << pind << "    const Bucket* __restrict bp = b_ptr;\n"
                 << pind << "    size_t idx = h & mask;\n";
            if (single_int) {
                out_ << pind << "    while (bp[idx].head1) { if (bp[idx].key == k.k0) [[likely]] return static_cast<int32_t>(bp[idx].head1 - 1U); idx = (idx + 1) & mask; }\n";
            } else {
                out_ << pind << "    while (bp[idx].hash) { if (bp[idx].hash == h && bp[idx].key == k) [[likely]] return static_cast<int32_t>(bp[idx].head1 - 1U); idx = (idx + 1) & mask; }\n";
            }
            out_ << pind << "    return -1;\n"
                 << pind << "}\n"
                 << pind << "inline int32_t find_head(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                 << pind << "    if (!bloom_may_contain(h)) return -1;\n"
                 << pind << "    return find_head_no_bloom(k, h);\n"
                 << pind << "}\n"
                 << pind << "void finalize_ptrs() { b_ptr = buckets.data(); r_ptr = row_ids.data(); n_ptr = next_node.data(); bl_ptr = bloom.data(); }\n";
        };
        if (is_parallel_join_build(js) || inv_s) {
            out_ << "struct JoinBuildTable_" << jid << " {\n"
                 << "    static constexpr size_t kJParts = 64;\n"
                 << "    " << bkt_decl << "\n"
                 << "    struct alignas(64) Part {\n"
                 << "        WarpVec<Bucket> buckets; WarpVec<int32_t> row_ids; WarpVec<int32_t> next_node; WarpVec<uint64_t> bloom;\n"
                 << "        const Bucket* b_ptr = nullptr; const int32_t* r_ptr = nullptr; const int32_t* n_ptr = nullptr; const uint64_t* bl_ptr = nullptr;\n";
            if (inv_s) out_ << "        WarpAtomic<uint8_t>* matched = nullptr; size_t matched_cap = 0;\n        ~Part() { warp_free(matched); }\n";
            out_ << "        size_t mask = 0, bloom_mask = 0; uint64_t use_bloom = 0;\n"
                 << "        void init(size_t est_rows, bool enable_bloom) {\n"
                 << "            row_ids.clear(); next_node.clear();\n"
                 << "            use_bloom = enable_bloom ? 1ULL : 0ULL;\n";
            if (inv_s) out_ << "            if (est_rows > matched_cap) { warp_free(matched); matched = static_cast<WarpAtomic<uint8_t>*>(warp_calloc(est_rows ? est_rows : 1ULL, sizeof(WarpAtomic<uint8_t>))); matched_cap = est_rows; } else { for (size_t _i = 0; _i < est_rows; ++_i) matched[_i].store(0, WARP_MO_RELAXED); }\n";
            out_ << "            if (est_rows == 0) { buckets.assign(1, Bucket{}); mask = 0; if (enable_bloom) { bloom.assign(1, 0ULL); bloom_mask = 0; } finalize_ptrs(); return; }\n"
                 << "            size_t cap = 64; while (cap < est_rows + (est_rows >> 1) + 64) cap <<= 1;\n";
            bool jk_trivial = true;
            for (auto kt : js.key_types) if (is_nested(kt)) jk_trivial = false;
            if (jk_trivial) {
                out_ << "            buckets.resize(cap); warp_memset(buckets.data(), 0, cap * sizeof(Bucket)); mask = cap - 1; row_ids.reserve(est_rows); next_node.reserve(est_rows);\n";
            } else {
                out_ << "            buckets.assign(cap, Bucket{}); mask = cap - 1; row_ids.reserve(est_rows); next_node.reserve(est_rows);\n";
            }
            out_ << "            if (enable_bloom) { size_t bw = 64; while (bw * 64 < est_rows * 12 + 1024) bw <<= 1; bloom.resize(bw); warp_memset(bloom.data(), 0, bw * sizeof(uint64_t)); bloom_mask = bw - 1; }\n"
                 << "            finalize_ptrs();\n"
                 << "        }\n";
            emit_jht_methods("        ");
            if (inv_s) {
                out_ << "        inline void mark_all(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                     << "            if (!bloom_may_contain(h)) return;\n"
                     << "            int32_t c = find_head_no_bloom(k, h);\n"
                     << "            while (c >= 0) {\n"
                     << "                if (!matched[static_cast<size_t>(c)].load(WARP_MO_RELAXED)) matched[static_cast<size_t>(c)].store(1, WARP_MO_RELAXED);\n"
                     << "                c = n_ptr[static_cast<size_t>(c)];\n"
                     << "            }\n"
                     << "        }\n";
            }
            out_ << "    };\n"
                 << "    Part parts[kJParts];\n"
                 << "};\n\n";
        } else {
            out_ << "struct JoinBuildTable_" << jid << " {\n"
                 << "    " << bkt_decl << "\n"
                 << "    WarpVec<Bucket> buckets; WarpVec<int32_t> row_ids; WarpVec<int32_t> next_node; WarpVec<uint64_t> bloom;\n"
                 << "    const Bucket* b_ptr = nullptr; const int32_t* r_ptr = nullptr; const int32_t* n_ptr = nullptr; const uint64_t* bl_ptr = nullptr;\n"
                 << "    size_t mask = 0, bloom_mask = 0; uint64_t use_bloom = 0;\n"
                 << "    void init(size_t est_rows, bool enable_bloom) {\n"
                 << "        row_ids.clear(); next_node.clear();\n"
                 << "        size_t cap = 64; while (cap < est_rows * 2 + 64) cap <<= 1;\n"
                 << "        buckets.assign(cap, Bucket{}); mask = cap - 1; row_ids.reserve(est_rows); next_node.reserve(est_rows); use_bloom = enable_bloom ? 1ULL : 0ULL;\n"
                 << "        if (enable_bloom) { size_t bw = 64; while (bw * 64 < est_rows * 12 + 1024) bw <<= 1; bloom.assign(bw, 0ULL); bloom_mask = bw - 1; }\n"
                 << "        finalize_ptrs();\n"
                 << "    }\n";
            emit_jht_methods("    ");
            out_ << "};\n\n";
        }
    }
}

void Codegen::emit_build_semi_checks(const JoinStep& js, int32_t slot, const std::string& ind) {
    for (size_t bi = 0; bi < js.build_semi_checks.size(); ++bi) {
        const auto& bsc = js.build_semi_checks[bi];
        int32_t tj = bsc.target_join_idx;
        const auto& tjs = p_.joins[static_cast<size_t>(tj)];
        std::string tjid = std::to_string(tj);
        if (tjs.perfect_join_range.has_value()) {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(bsc.keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
            for (const auto& s : ks) out_ << ind << s << "\n";
            if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
            out_ << ind << "if (!jht_" << tjid << ".contains_key(static_cast<int64_t>(" << kv << "))) continue;\n";
        } else {
            std::string bkv = "_bsk_" + std::to_string(slot) + "_" + std::to_string(bi);
            out_ << ind << "JoinKey_" << tjid << " " << bkv << "{};\n";
            emit_join_key_pack(bsc.keys, tjs.key_types, bkv, ind, "0", slot, "r_row", "continue;");
            std::string bhv = "_bsh_" + std::to_string(slot) + "_" + std::to_string(bi);
            out_ << ind << "uint64_t " << bhv << " = hash_join_key_" << tjid << "(" << bkv << ");\n";
            if (is_parallel_join_build(tjs)) {
                out_ << ind << "if (jht_" << tjid << ".parts[" << bhv << " >> 58].find_head(" << bkv << ", " << bhv << ") < 0) continue;\n";
            } else {
                out_ << ind << "if (jht_" << tjid << ".find_head(" << bkv << ", " << bhv << ") < 0) continue;\n";
            }
        }
    }
}

void Codegen::emit_join_builds() {
    if (is_inverted_semi()) {
        const auto& js = p_.joins[0];
        out_ << "    WarpVec<int32_t> semi_matched_rows;\n"
             << "    {\n"
             << "        " << (uses_spill_ ? "" : "static ") << "JoinBuildTable_0 jht_0;\n"
             << "        struct SemiTmp { uint64_t h; JoinKey_0 k; int32_t row_id; };\n"
             << "        unsigned bt = static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(static_cast<int64_t>(nthreads), (t_rows[0] + 8191LL) / 8192LL)));\n"
             << "        WarpVec<WarpVec<SemiTmp>> t_parts(static_cast<size_t>(bt) * 64ULL);\n"
             << "        WarpAtomic<size_t> is_next_rg{0};\n"
             << "        auto p1 = [&](unsigned tid) {\n";
        emit_hoist_worker_ptrs("            ", false, 0);
        out_ << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * 64ULL;\n"
             << "            size_t est = warp_min<size_t>(2048ULL, static_cast<size_t>((t_rows[0] / bt) / 128 + 16));\n"
             << "            for (size_t p = 0; p < 64ULL; ++p) lp[p].reserve(est);\n"
             << "            for (;;) {\n"
             << "                size_t pos = is_next_rg.fetch_add(1, WARP_MO_RELAXED);\n"
             << "                if (pos >= active_rgs.size()) break;\n"
             << "                int64_t rlo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
             << "                int64_t rhi = warp_min(t_rows[0], rlo + rg_size);\n"
             << "                for (int64_t i = rlo; i < rhi; ++i) {\n";
        emit_tomb_skip(0, "i", "                    ");
        {
            std::vector<std::string> pf;
            auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
            for (const auto& s : pf) out_ << "                    " << s << "\n";
            out_ << "                    if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }
        out_ << "                    JoinKey_0 jk{};\n";
        emit_join_key_pack(js.probe_keys, js.key_types, "jk", "                    ", "i", -1, "r_row", "continue;");
        out_ << "                    uint64_t h = hash_join_key_0(jk);\n"
             << "                    lp[h >> 58].push_back({h, jk, static_cast<int32_t>(i)});\n"
             << "                }\n            }\n        };\n"
             << "        warp_parallel(bt, p1);\n"
             << "        WarpAtomic<size_t> next_p{0};\n"
             << "        auto p2 = [&](unsigned) {\n"
             << "            for (;;) {\n"
             << "                size_t pid = next_p.fetch_add(1, WARP_MO_RELAXED);\n"
             << "                if (pid >= 64ULL) break;\n"
             << "                size_t cnt = 0;\n"
             << "                for (unsigned t = 0; t < bt; ++t) cnt += t_parts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
             << "                auto& pt = jht_0.parts[pid];\n"
             << "                pt.init(cnt, true);\n"
             << "                for (unsigned t = 0; t < bt; ++t) {\n"
             << "                    auto& vec = t_parts[static_cast<size_t>(t) * 64ULL + pid];\n"
             << "                    for (const auto& br : vec) pt.insert(br.k, br.h, br.row_id);\n"
             << (uses_spill_ ? "                    WarpVec<SemiTmp>().swap(vec);\n"
                             : "                    vec.clear();\n")
             << "                }\n"
             << "                pt.finalize_ptrs();\n"
             << "            }\n        };\n"
             << "        warp_parallel(bt, p2);\n"
             << "        WarpAtomic<int64_t> next_p3{0};\n"
             << "        auto p3 = [&](unsigned) {\n";
        emit_hoist_worker_ptrs("            ", false, 1);
        out_ << "            const auto* __restrict _jparts_0 = jht_0.parts;\n"
             << "            bool has_pk = false; JoinKey_0 prev_k{};\n"
             << "            for (;;) {\n"
             << "                int64_t rlo = next_p3.fetch_add(65536LL, WARP_MO_RELAXED);\n"
             << "                if (rlo >= t_rows[1]) break;\n"
             << "                int64_t rhi = warp_min<int64_t>(t_rows[1], rlo + 65536LL);\n"
             << "                for (int64_t r_blk = rlo; r_blk < rhi; r_blk += 64) {\n"
             << "                int64_t r_end = (r_blk + 64 < rhi) ? (r_blk + 64) : rhi;\n"
             << "                JoinKey_0 _bk[64]; uint64_t _bh[64]; int64_t _bn = 0;\n"
             << "                for (int64_t r_row = r_blk; r_row < r_end; ++r_row) {\n";
        emit_tomb_skip(1, "r_row", "                    ");
        if (js.build_filter) {
            std::vector<std::string> bs;
            auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, 1, "r_row");
            for (const auto& s : bs) out_ << "                    " << s << "\n";
            out_ << "                    if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
        }
        out_ << "                    JoinKey_0 bk{};\n";
        emit_join_key_pack(js.build_keys, js.key_types, "bk", "                    ", "0", 1, "r_row", "continue;");
        out_ << "                    if (has_pk && bk == prev_k) continue;\n"
             << "                    has_pk = true; prev_k = bk;\n"
             << "                    uint64_t h = hash_join_key_0(bk);\n"
             << "                    const auto& _pt = _jparts_0[h >> 58];\n"
             << "                    WARP_PREFETCH(&_pt.bl_ptr[(h >> 16) & _pt.bloom_mask]);\n"
             << "                    _bk[_bn] = bk; _bh[_bn] = h; ++_bn;\n"
             << "                }\n"
             << "                int32_t _bm[64]; int64_t _bmn = 0;\n"
             << "                for (int64_t _q = 0; _q < _bn; ++_q) {\n"
             << "                    const auto& _pt = _jparts_0[_bh[_q] >> 58];\n"
             << "                    if (!_pt.bloom_may_contain_on(_bh[_q])) continue;\n"
             << "                    WARP_PREFETCH(&_pt.b_ptr[_bh[_q] & _pt.mask]);\n"
             << "                    _bm[_bmn++] = static_cast<int32_t>(_q);\n"
             << "                }\n"
             << "                for (int64_t _qi = 0; _qi < _bmn; ++_qi) {\n"
             << "                    int64_t _q = _bm[_qi];\n"
             << "                    const auto& _pt = _jparts_0[_bh[_q] >> 58];\n"
             << "                    int32_t _c = _pt.find_head_no_bloom(_bk[_q], _bh[_q]);\n"
             << "                    while (_c >= 0) {\n"
             << "                        if (!_pt.matched[static_cast<size_t>(_c)].load(WARP_MO_RELAXED)) _pt.matched[static_cast<size_t>(_c)].store(1, WARP_MO_RELAXED);\n"
             << "                        _c = _pt.n_ptr[static_cast<size_t>(_c)];\n"
             << "                    }\n"
             << "                }\n"
             << "                }\n"
             << "            }\n        };\n"
             << "        warp_parallel(bt, p3);\n"
             << "        size_t total_m = 0;\n"
             << "        for (size_t pid = 0; pid < 64ULL; ++pid) {\n"
             << "            const auto& pt = jht_0.parts[pid];\n"
             << "            for (size_t c = 0; c < pt.row_ids.size(); ++c) if (pt.matched[c].load(WARP_MO_RELAXED)) ++total_m;\n"
             << "        }\n"
             << "        semi_matched_rows.reserve(total_m);\n"
             << "        for (size_t pid = 0; pid < 64ULL; ++pid) {\n"
             << "            const auto& pt = jht_0.parts[pid];\n"
             << "            for (size_t c = 0; c < pt.row_ids.size(); ++c) if (pt.matched[c].load(WARP_MO_RELAXED)) semi_matched_rows.push_back(pt.row_ids[c]);\n"
             << "        }\n"
             << "    }\n";
        return;
    }

    // Build joins in topological build order (smallest/most-selective dimensions first -> largest intermediates last!)
    std::vector<int32_t> b_ord = p_.join_build_order;
    if (b_ord.size() != p_.joins.size()) {
        b_ord.clear();
        for (int j_idx = static_cast<int>(p_.joins.size()) - 1; j_idx >= 0; --j_idx) b_ord.push_back(j_idx);
    }
    for (int32_t j_idx : b_ord) {
        size_t j = static_cast<size_t>(j_idx);
        if (j == 0 && use_grace_spill_join()) continue;
        if (join_handled_by_witness(j)) continue;
        const auto& js = p_.joins[j];
        if (js.late_build_inverted) continue;
        std::string jid = std::to_string(j);
        int32_t slot = js.table_slot;
        std::string rc_var = "t_rows[" + std::to_string(slot) + "]";
        if (js.join_type == "CROSS") continue;

        if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
            out_ << "    AsofTable_" << jid << " jht_" << jid << ";\n";
            int64_t alo = 0, ahi = 0;
            bool dense_asof = !js.key_types.empty() && is_dense_asof(js, alo, ahi);
            if (dense_asof) {
                // Parallel 2-pass CSR build for dense integer ASOF keys (preserves per-bucket ts order!)
                std::vector<std::string> filt_s, ts_s, ks_s;
                std::string b_cond;
                if (js.build_filter) {
                    auto [bv, bok] = emit_expr(js.build_filter, filt_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    b_cond = "((" + bok + ") && ((" + bv + ") != 0))";
                }
                auto [tv, tok] = emit_expr(js.asof_build_expr, ts_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                auto [kv0, kok0] = emit_expr(js.build_keys[0], ks_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                uint64_t span = static_cast<uint64_t>(ahi - alo + 1);
                out_ << "    {\n"
                     << "        unsigned bt = (" << rc_var << " >= 65536 && kAsofSpan_" << jid << " <= 16384ULL) ? req_threads : 1U;\n"
                     << "        WarpVec<WarpVec<uint32_t>> t_cnt(bt, WarpVec<uint32_t>(kAsofSpan_" << jid << ", 0U));\n"
                     << "        auto cnt_fn = [&](unsigned tid) {\n";
                emit_hoist_worker_ptrs("            ", false, slot);
                out_ << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                     << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                     << "            uint32_t* __restrict c = t_cnt[tid].data();\n"
                     << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                emit_tomb_skip(slot, "r_row", "                ");
                for (const auto& s : filt_s) out_ << "                " << s << "\n";
                if (!b_cond.empty()) out_ << "                if (!" << b_cond << ") continue;\n";
                for (const auto& s : ts_s) out_ << "                " << s << "\n";
                if (tok != "true") out_ << "                if (!(" << tok << ")) continue;\n";
                for (const auto& s : ks_s) out_ << "                " << s << "\n";
                if (kok0 != "true") out_ << "                if (!(" << kok0 << ")) continue;\n";
                out_ << "                uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv0 << ")) - static_cast<uint64_t>(kAsofLo_" << jid << ");\n"
                     << "                if (u < kAsofSpan_" << jid << ") ++c[u];\n"
                     << "            }\n        };\n"
                     << "        warp_parallel(bt, cnt_fn);\n"
                     << "        jht_" << jid << ".offsets.resize(kAsofSpan_" << jid << " + 1ULL);\n"
                     << "        uint32_t running = 0;\n"
                     << "        for (size_t b = 0; b < kAsofSpan_" << jid << "; ++b) {\n"
                     << "            jht_" << jid << ".offsets[b] = running;\n"
                     << "            for (unsigned t = 0; t < bt; ++t) { uint32_t cnt = t_cnt[t][b]; t_cnt[t][b] = running; running += cnt; }\n"
                     << "        }\n"
                     << "        jht_" << jid << ".offsets[kAsofSpan_" << jid << "] = running;\n"
                     << "        jht_" << jid << ".entries.resize(running);\n"
                     << "        auto scat_fn = [&](unsigned tid) {\n";
                emit_hoist_worker_ptrs("            ", false, slot);
                out_ << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                     << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                     << "            uint32_t* __restrict pos = t_cnt[tid].data();\n"
                     << "            AsofEntry_" << jid << "* __restrict dst = jht_" << jid << ".entries.data();\n"
                     << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                (void)span;
                emit_tomb_skip(slot, "r_row", "                ");
                for (const auto& s : filt_s) out_ << "                " << s << "\n";
                if (!b_cond.empty()) out_ << "                if (!" << b_cond << ") continue;\n";
                for (const auto& s : ts_s) out_ << "                " << s << "\n";
                if (tok != "true") out_ << "                if (!(" << tok << ")) continue;\n";
                for (const auto& s : ks_s) out_ << "                " << s << "\n";
                if (kok0 != "true") out_ << "                if (!(" << kok0 << ")) continue;\n";
                out_ << "                uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv0 << ")) - static_cast<uint64_t>(kAsofLo_" << jid << ");\n"
                     << "                if (u < kAsofSpan_" << jid << ") dst[pos[u]++] = {static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row)};\n"
                     << "            }\n        };\n"
                     << "        warp_parallel(bt, scat_fn);\n"
                     << "    }\n";
                out_ << "    jht_" << jid << ".finalize(req_threads);\n";
                continue;
            }
            out_ << "    jht_" << jid << ".init(static_cast<size_t>(" << rc_var << "));\n";
            out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
            emit_tomb_skip(slot, "r_row", "        ");
            if (js.build_filter) {
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                for (const auto& s : bs) out_ << "        " << s << "\n";
                out_ << "        if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
            }
            std::vector<std::string> ts_s;
            auto [tv, tok] = emit_expr(js.asof_build_expr, ts_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
            for (const auto& s : ts_s) out_ << "        " << s << "\n";
            if (tok != "true") out_ << "        if (!(" << tok << ")) continue;\n";
            if (js.key_types.empty()) {
                out_ << "        jht_" << jid << ".insert(static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row));\n";
            } else {
                out_ << "        JoinKey_" << jid << " jk{};\n";
                emit_join_key_pack(js.build_keys, js.key_types, "jk", "        ", "0", slot, "r_row", "continue;");
                out_ << "        jht_" << jid << ".insert(jk, hash_join_key_" << jid << "(jk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row));\n";
            }
            out_ << "    }\n";
            out_ << "    jht_" << jid << ".finalize(req_threads);\n";
            continue;
        }

        if (js.perfect_join_range.has_value()) {
            auto bs_it = build_stream_lz4_cols_.find(slot);
            bool has_blz4 = (bs_it != build_stream_lz4_cols_.end() && !bs_it->second.empty());
            int64_t brg_sz = js.build_table ? js.build_table->row_group_size : 65536LL;
            auto blz4_masks = has_blz4 ? collect_rg_like_masks(js.build_filter, slot, bs_it->second) : std::vector<RgLikeSpec>{};
            auto emit_blz4_decls = [&](const std::string& ind) {
                if (!has_blz4) return;
                for (int32_t ci : bs_it->second) out_ << ind << "StrLz4Rg s" << slot << "_c" << ci << "_rg;\n";
                for (const auto& sp : blz4_masks) out_ << ind << "WarpVec<uint8_t> " << sp.var_name << "_v;\n";
            };
            auto emit_blz4_decode = [&](const std::string& ind) {
                if (!has_blz4) return;
                for (int32_t ci : bs_it->second) out_ << ind << "s" << slot << "_c" << ci << "_rg.decode_rg(s" << slot << "_c" << ci << "_raw, static_cast<int32_t>(_bg), static_cast<size_t>(b_hi - b_lo));\n";
                for (const auto& sp : blz4_masks) {
                    out_ << ind << "s" << sp.slot << "_c" << sp.col_index << "_rg.build_contains_mask(" << sp.var_name << "_v, \""
                         << cpp_escape(sp.s1) << "\", " << sp.s1.size() << "U, ";
                    if (sp.s2.empty()) out_ << "nullptr, 0U";
                    else out_ << "\"" << cpp_escape(sp.s2) << "\", " << sp.s2.size() << "U";
                    out_ << ");\n"
                         << ind << "const uint8_t* __restrict " << sp.var_name << " = " << sp.var_name << "_v.data();\n";
                }
            };
            auto bind_blz4_masks = [&]() {
                rg_like_masks_.clear();
                for (const auto& sp : blz4_masks) {
                    std::string mkey = std::to_string(sp.slot) + ":" + std::to_string(sp.col_index) + ":" + sp.s1 + "\x1f" + sp.s2;
                    rg_like_masks_[mkey] = sp.var_name;
                }
            };
            if (is_unfiltered_identity_pj(js)) {
                out_ << "    PerfectJoinTable_" << jid << " jht_" << jid << ";\n";
                continue;
            }
            out_ << "    " << (uses_spill_ ? "" : "static ") << "PerfectJoinTable_" << jid << " jht_" << jid << ";\n"
                 << "    {\n"
                 << "        unsigned bt = (" << rc_var << " >= 65536 && req_threads > 1) ? static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(static_cast<int64_t>(req_threads), (" << rc_var << " + 8191LL) / 8192LL))) : 1U;\n";
            if (is_bitset_only_pj(js)) {
                out_ << "        constexpr size_t kNWords = static_cast<size_t>((kJoinSpan_" << jid << " + 63ULL) / 64ULL);\n";
                out_ << "        if (bt > 1U && kNWords <= 65536ULL) {\n"
                     << "            WarpVec<WarpVec<uint64_t>> t_bits(bt);\n";
                if (has_blz4) out_ << "            int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n            WarpAtomic<int64_t> next_brg{0};\n";
                out_ << "            auto p1 = [&](unsigned tid) {\n"
                     << "                t_bits[tid].assign(kNWords, 0ULL);\n"
                     << "                uint64_t* __restrict lbp = t_bits[tid].data();\n";
                emit_hoist_worker_ptrs("                ", false, slot);
                emit_blz4_decls("                ");
                if (has_blz4) {
                    out_ << "                for (;;) {\n                    int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                    if (_bg >= n_brg) break;\n                    int64_t b_lo = _bg * " << brg_sz << "LL;\n                    int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                    emit_blz4_decode("                    ");
                    out_ << "                    for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
                } else {
                    out_ << "                int64_t rlo = (" << rc_var << " * tid) / bt;\n                int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n                for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                }
                std::string ind = has_blz4 ? "                        " : "                    ";
                emit_tomb_skip(slot, "r_row", ind);
                if (js.build_filter) {
                    bind_blz4_masks();
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    rg_like_masks_.clear();
                    for (const auto& s : bs) out_ << ind << s << "\n";
                    out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, ind);
                {
                    std::vector<std::string> ks;
                    auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : ks) out_ << ind << s << "\n";
                    if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                    out_ << ind << "uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n"
                         << ind << "if (u < kJoinSpan_" << jid << ") lbp[u >> 6] |= (1ULL << (u & 63));\n";
                }
                if (has_blz4) out_ << "                    }\n                }\n            };\n";
                else out_ << "                }\n            };\n";
                out_ << "            warp_parallel(bt, p1);\n"
                     << "            jht_" << jid << ".bits.resize(kNWords);\n"
                     << "            auto p2 = [&](unsigned tid) {\n"
                     << "                size_t wlo = (kNWords * tid) / bt;\n"
                     << "                size_t whi = (kNWords * (tid + 1)) / bt;\n"
                     << "                uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n"
                     << "                for (size_t w = wlo; w < whi; ++w) {\n"
                     << "                    uint64_t v = 0ULL;\n"
                     << "                    for (unsigned t = 0; t < bt; ++t) v |= t_bits[t][w];\n"
                     << "                    bp[w] = v;\n"
                     << "                }\n"
                     << "            };\n"
                     << "            warp_parallel(bt, p2);\n"
                     << "        } else {\n"
                     << "            jht_" << jid << ".bits.assign(kNWords, 0ULL);\n"
                     << "            uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n";
                if (has_blz4) out_ << "            int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n            WarpAtomic<int64_t> next_brg{0};\n";
                out_ << "            auto p1 = [&](unsigned tid) {\n"
                     << "                uint64_t cur_w = ~0ULL, cur_m = 0ULL;\n";
                emit_hoist_worker_ptrs("                ", false, slot);
                emit_blz4_decls("                ");
                if (has_blz4) {
                    out_ << "                (void)tid;\n                for (;;) {\n                    int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                    if (_bg >= n_brg) break;\n                    int64_t b_lo = _bg * " << brg_sz << "LL;\n                    int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                    emit_blz4_decode("                    ");
                    out_ << "                    for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
                } else {
                    out_ << "                int64_t rlo = (" << rc_var << " * tid) / bt;\n                int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n                for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                }
                emit_tomb_skip(slot, "r_row", ind);
                if (js.build_filter) {
                    bind_blz4_masks();
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    rg_like_masks_.clear();
                    for (const auto& s : bs) out_ << ind << s << "\n";
                    out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, ind);
                {
                    std::vector<std::string> ks;
                    auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : ks) out_ << ind << s << "\n";
                    if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                    out_ << ind << "uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n"
                         << ind << "if (u < kJoinSpan_" << jid << ") {\n"
                         << ind << "    uint64_t w = u >> 6, m = 1ULL << (u & 63);\n"
                         << ind << "    if (w == cur_w) cur_m |= m;\n"
                         << ind << "    else { if (cur_m) { if (bt == 1U) bp[cur_w] |= cur_m; else __atomic_fetch_or(&bp[cur_w], cur_m, __ATOMIC_RELAXED); } cur_w = w; cur_m = m; }\n"
                         << ind << "}\n";
                }
                if (has_blz4) out_ << "                    }\n                }\n";
                else out_ << "                }\n";
                out_ << "                if (cur_m) { if (bt == 1U) bp[cur_w] |= cur_m; else __atomic_fetch_or(&bp[cur_w], cur_m, __ATOMIC_RELAXED); }\n"
                     << "            };\n"
                     << "            warp_parallel(bt, p1);\n"
                     << "        }\n"
                     << "    }\n";
            } else if (is_identity_pj(js)) {
                // Filtered/semi-checked Identity-Indexed Join: 1-bit/row word-aligned zero-atomic parallel build!
                out_ << "        constexpr size_t kNWords = static_cast<size_t>((kJoinSpan_" << jid << " + 63ULL) / 64ULL);\n"
                     << "        jht_" << jid << ".bits.resize(kNWords);\n"
                     << "        if (kNWords) warp_memset(jht_" << jid << ".bits.data(), 0, kNWords * sizeof(uint64_t));\n"
                     << "        uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n";
                if (has_blz4) out_ << "        int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n        WarpAtomic<int64_t> next_brg{0};\n";
                bool can_bl_id = (!has_blz4) && !slot_has_tombstones(slot) && (!js.build_filter || is_branchless_safe(js.build_filter)) && (js.build_semi_checks.size() <= 1);
                if (can_bl_id && js.build_semi_checks.size() == 1) {
                    const auto& bsc = js.build_semi_checks[0];
                    const auto& tjs = p_.joins[static_cast<size_t>(bsc.target_join_idx)];
                    if (!tjs.perfect_join_range.has_value() || !is_branchless_safe(bsc.keys[0])) can_bl_id = false;
                }
                out_ << "        auto p1 = [&](unsigned tid) {\n";
                emit_hoist_worker_ptrs("            ", false, slot);
                if (can_bl_id && js.build_semi_checks.size() == 1) {
                    std::string tjid = std::to_string(js.build_semi_checks[0].target_join_idx);
                    out_ << "            const auto _bsv_0 = jht_" << tjid << ".view();\n";
                }
                emit_blz4_decls("            ");
                if (has_blz4) {
                    out_ << "            (void)tid;\n            for (;;) {\n                int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                if (_bg >= n_brg) break;\n                int64_t b_lo = _bg * " << brg_sz << "LL;\n                int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                    emit_blz4_decode("                ");
                    out_ << "                size_t wlo = static_cast<size_t>(b_lo >> 6);\n"
                         << "                size_t whi = static_cast<size_t>((b_hi + 63LL) >> 6);\n"
                         << "                for (size_t w = wlo; w < whi; ++w) {\n"
                         << "                    int64_t r0 = static_cast<int64_t>(w << 6);\n"
                         << "                    int64_t r1 = warp_min<int64_t>(b_hi, r0 + 64LL);\n"
                         << "                    uint64_t wm = 0ULL;\n"
                         << "                    for (int64_t r_row = r0; r_row < r1; ++r_row) {\n";
                } else {
                    out_ << "            size_t wlo = (kNWords * tid) / bt;\n"
                         << "            size_t whi = (kNWords * (tid + 1)) / bt;\n"
                         << "            for (size_t w = wlo; w < whi; ++w) {\n"
                         << "                int64_t r0 = static_cast<int64_t>(w << 6);\n"
                         << "                int64_t r1 = warp_min<int64_t>(" << rc_var << ", r0 + 64LL);\n"
                         << "                uint64_t wm = 0ULL;\n"
                         << "                for (int64_t r_row = r0; r_row < r1; ++r_row) {\n";
                }
                std::string ind = has_blz4 ? "                        " : "                    ";
                if (can_bl_id) {
                    std::string cond_expr = "1ULL";
                    if (js.build_filter) {
                        std::vector<std::string> bs;
                        auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, true, slot, "r_row");
                        for (const auto& s : bs) out_ << ind << s << "\n";
                        cond_expr = "(((" + bok + ") && ((" + bv + ") != 0)) ? 1ULL : 0ULL)";
                    }
                    if (js.build_semi_checks.size() == 1) {
                        const auto& bsc = js.build_semi_checks[0];
                        std::string tjid = std::to_string(bsc.target_join_idx);
                        std::vector<std::string> ks;
                        auto [kv, kok] = emit_expr(bsc.keys[0], ks, "0", "st", "gk", "wr", nullptr, true, slot, "r_row");
                        for (const auto& s : ks) out_ << ind << s << "\n";
                        std::string scond = "((" + kok + ") ? static_cast<uint64_t>(_bsv_0.bit_contains(static_cast<uint64_t>(static_cast<int64_t>(" + kv + ")) - static_cast<uint64_t>(kJoinLo_" + tjid + "))) : 0ULL)";
                        cond_expr = (cond_expr == "1ULL") ? scond : ("(" + cond_expr + " & " + scond + ")");
                    }
                    out_ << ind << "wm |= (" << cond_expr << " << static_cast<unsigned>(r_row - r0));\n";
                } else {
                    emit_tomb_skip(slot, "r_row", ind);
                    if (js.build_filter) {
                        bind_blz4_masks();
                        std::vector<std::string> bs;
                        auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                        rg_like_masks_.clear();
                        for (const auto& s : bs) out_ << ind << s << "\n";
                        out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                    }
                    emit_build_semi_checks(js, slot, ind);
                    out_ << ind << "wm |= (1ULL << static_cast<unsigned>(r_row - r0));\n";
                }
                if (has_blz4) {
                    out_ << "                    }\n                    bp[w] = wm;\n                }\n            }\n        };\n";
                } else {
                    out_ << "                }\n                bp[w] = wm;\n            }\n        };\n";
                }
                out_ << "        warp_parallel(bt, p1);\n"
                     << "    }\n";
            } else if (is_unique_pj(js)) {
                bool ubits = unique_pj_uses_bits(js);
                out_ << "        jht_" << jid << ".row_id.assign(kJoinSpan_" << jid << ", -1);\n"
                     << "        int32_t* __restrict u_rp = jht_" << jid << ".row_id.data();\n";
                if (ubits) {
                    out_ << "        constexpr size_t kNWords = static_cast<size_t>((kJoinSpan_" << jid << " + 63ULL) / 64ULL);\n"
                         << "        jht_" << jid << ".bits.assign(kNWords, 0ULL);\n"
                         << "        uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n";
                }
                if (has_blz4) out_ << "        int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n        WarpAtomic<int64_t> next_brg{0};\n";
                out_ << "        auto p1 = [&](unsigned tid) {\n";
                emit_hoist_worker_ptrs("            ", false, slot);
                if (ubits) out_ << "            uint64_t cur_w = ~0ULL, cur_m = 0ULL;\n";
                emit_blz4_decls("            ");
                if (has_blz4) {
                    out_ << "            (void)tid;\n            for (;;) {\n                int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                if (_bg >= n_brg) break;\n                int64_t b_lo = _bg * " << brg_sz << "LL;\n                int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                    emit_blz4_decode("                ");
                    out_ << "                for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
                } else {
                    out_ << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                }
                std::string ind = has_blz4 ? "                    " : "                ";
                emit_tomb_skip(slot, "r_row", ind);
                if (js.build_filter) {
                    bind_blz4_masks();
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    rg_like_masks_.clear();
                    for (const auto& s : bs) out_ << ind << s << "\n";
                    out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, ind);
                {
                    std::vector<std::string> ks;
                    auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : ks) out_ << ind << s << "\n";
                    if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                    out_ << ind << "uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n";
                    if (ubits) {
                        out_ << ind << "if (u < kJoinSpan_" << jid << ") {\n"
                             << ind << "    u_rp[u] = static_cast<int32_t>(r_row);\n"
                             << ind << "    uint64_t w = u >> 6, m = 1ULL << (u & 63);\n"
                             << ind << "    if (w == cur_w) cur_m |= m;\n"
                             << ind << "    else { if (cur_m) { if (bt == 1U) bp[cur_w] |= cur_m; else __atomic_fetch_or(&bp[cur_w], cur_m, __ATOMIC_RELAXED); } cur_w = w; cur_m = m; }\n"
                             << ind << "}\n";
                    } else {
                        out_ << ind << "if (u < kJoinSpan_" << jid << ") u_rp[u] = static_cast<int32_t>(r_row);\n";
                    }
                }
                if (has_blz4) out_ << "                }\n            }\n";
                else out_ << "            }\n";
                if (ubits) out_ << "            if (cur_m) { if (bt == 1U) bp[cur_w] |= cur_m; else __atomic_fetch_or(&bp[cur_w], cur_m, __ATOMIC_RELAXED); }\n";
                out_ << "        };\n"
                     << "        warp_parallel(bt, p1);\n"
                     << "    }\n";
            } else {
                out_ << "        struct PjTmp_" << jid << " { uint32_t u; int32_t row_id; };\n"
                     << "        constexpr uint64_t kSliceSz = (((kJoinSpan_" << jid << " + 63ULL) / 64ULL) + 63ULL) & ~63ULL;\n"
                     << "        constexpr size_t kNSlices = static_cast<size_t>((kJoinSpan_" << jid << " + kSliceSz - 1ULL) / kSliceSz);\n"
                     << "        WarpVec<WarpVec<PjTmp_" << jid << ">> t_parts(static_cast<size_t>(bt) * kNSlices);\n";
                if (has_blz4) out_ << "        int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n        WarpAtomic<int64_t> next_brg{0};\n";
                out_ << "        auto p1 = [&](unsigned tid) {\n"
                     << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * kNSlices;\n";
                emit_hoist_worker_ptrs("            ", false, slot);
                emit_blz4_decls("            ");
                if (has_blz4) {
                    out_ << "            for (;;) {\n                int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                if (_bg >= n_brg) break;\n                int64_t b_lo = _bg * " << brg_sz << "LL;\n                int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                    emit_blz4_decode("                ");
                    out_ << "                for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
                } else {
                    out_ << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                         << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                         << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                }
                std::string ind = has_blz4 ? "                    " : "                ";
                emit_tomb_skip(slot, "r_row", ind);
                if (js.build_filter) {
                    bind_blz4_masks();
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    rg_like_masks_.clear();
                    for (const auto& s : bs) out_ << ind << s << "\n";
                    out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, ind);
                {
                    std::vector<std::string> ks;
                    auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : ks) out_ << ind << s << "\n";
                    if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                    out_ << ind << "uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n"
                         << ind << "if (u < kJoinSpan_" << jid << ") lp[u / kSliceSz].push_back({static_cast<uint32_t>(u), static_cast<int32_t>(r_row)});\n";
                }
                if (has_blz4) out_ << "                }\n            }\n        };\n";
                else out_ << "            }\n        };\n";
                out_ << "        warp_parallel(bt, p1);\n"
                     << "        WarpVec<uint32_t> slice_base(kNSlices + 1ULL, 0U);\n"
                     << "        uint32_t total_surv = 0;\n"
                     << "        for (size_t s = 0; s < kNSlices; ++s) {\n"
                     << "            slice_base[s] = total_surv;\n"
                     << "            for (unsigned t = 0; t < bt; ++t) total_surv += static_cast<uint32_t>(t_parts[static_cast<size_t>(t) * kNSlices + s].size());\n"
                     << "        }\n"
                     << "        slice_base[kNSlices] = total_surv;\n"
                     << "        jht_" << jid << ".bits.resize((kJoinSpan_" << jid << " + 63ULL) / 64ULL);\n"
                     << "        if (!jht_" << jid << ".bits.empty()) warp_memset(jht_" << jid << ".bits.data(), 0, jht_" << jid << ".bits.size() * sizeof(uint64_t));\n"
                     << "        jht_" << jid << ".offsets.resize(kJoinSpan_" << jid << " + 1ULL);\n"
                     << "        warp_memset(jht_" << jid << ".offsets.data(), 0, jht_" << jid << ".offsets.size() * sizeof(uint32_t));\n"
                     << "        jht_" << jid << ".row_ids.resize(total_surv);\n"
                     << "        WarpAtomic<size_t> next_s{0};\n"
                     << "        auto p2 = [&](unsigned) {\n"
                     << "            for (;;) {\n"
                     << "                size_t sid = next_s.fetch_add(1, WARP_MO_RELAXED);\n"
                     << "                if (sid >= kNSlices) break;\n"
                     << "                uint64_t u_lo = static_cast<uint64_t>(sid) * kSliceSz;\n"
                     << "                uint64_t u_hi = warp_min<uint64_t>(kJoinSpan_" << jid << ", u_lo + kSliceSz);\n"
                     << "                size_t slen = static_cast<size_t>(u_hi - u_lo);\n"
                     << "                WarpVec<uint32_t> cnt(slen, 0U);\n"
                     << "                uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n"
                     << "                for (unsigned t = 0; t < bt; ++t) {\n"
                     << "                    for (const auto& br : t_parts[static_cast<size_t>(t) * kNSlices + sid]) {\n"
                     << "                        ++cnt[br.u - u_lo];\n"
                     << "                        bp[br.u >> 6] |= (1ULL << (br.u & 63));\n"
                     << "                    }\n"
                     << "                }\n"
                     << "                uint32_t running = slice_base[sid];\n"
                     << "                uint32_t* __restrict offp = jht_" << jid << ".offsets.data();\n"
                     << "                for (size_t d = 0; d < slen; ++d) { offp[u_lo + d] = running; uint32_t c = cnt[d]; cnt[d] = running; running += c; }\n"
                     << "                int32_t* __restrict rp = jht_" << jid << ".row_ids.data();\n"
                     << "                for (unsigned t = 0; t < bt; ++t) {\n"
                     << "                    auto& vec = t_parts[static_cast<size_t>(t) * kNSlices + sid];\n"
                     << "                    for (const auto& br : vec) rp[cnt[br.u - u_lo]++] = br.row_id;\n"
                     << (uses_spill_ ? "                    WarpVec<PjTmp_" + jid + ">().swap(vec);\n"
                                     : "                    vec.clear();\n")
                     << "                }\n"
                     << "            }\n        };\n"
                     << "        warp_parallel(kNSlices <= 1 ? 1U : bt, p2);\n"
                     << "        jht_" << jid << ".offsets[kJoinSpan_" << jid << "] = total_surv;\n"
                     << "    }\n";
            }
            continue;
        }

        bool track_outer = (js.join_type == "FULL" || js.join_type == "RIGHT");
        bool has_bfilt = (js.build_filter != nullptr || !js.build_semi_checks.empty() || slot_has_tombstones(slot));
        if (track_outer) {
            out_ << "    WarpVec<WarpAtomic<uint8_t>> r_matched_" << jid << "(static_cast<size_t>(" << rc_var << "));\n";
            out_ << "    for (auto& m : r_matched_" << jid << ") m.store(" << (has_bfilt ? "1" : "0") << ", WARP_MO_RELAXED);\n";
        }
        out_ << "    " << (uses_spill_ ? "" : "static ") << "JoinBuildTable_" << jid << " jht_" << jid << ";\n";
        {
        auto bs_it = build_stream_lz4_cols_.find(slot);
        bool has_blz4 = (bs_it != build_stream_lz4_cols_.end() && !bs_it->second.empty());
        int64_t brg_sz = js.build_table ? js.build_table->row_group_size : 65536LL;
        auto blz4_masks = has_blz4 ? collect_rg_like_masks(js.build_filter, slot, bs_it->second) : std::vector<RgLikeSpec>{};
        auto bind_blz4_masks = [&]() {
            rg_like_masks_.clear();
            for (const auto& sp : blz4_masks) {
                std::string mkey = std::to_string(sp.slot) + ":" + std::to_string(sp.col_index) + ":" + sp.s1 + "\x1f" + sp.s2;
                rg_like_masks_[mkey] = sp.var_name;
            }
        };
        if (is_parallel_join_build(js)) {
            out_ << "    {\n"
                 << "        struct BuildTmp_" << jid << " { uint64_t h; JoinKey_" << jid << " k; int32_t row_id; };\n"
                 << "        unsigned bt = static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(static_cast<int64_t>(req_threads), (" << rc_var << " + 8191LL) / 8192LL)));\n"
                 << "        WarpVec<WarpVec<BuildTmp_" << jid << ">> t_parts(static_cast<size_t>(bt) * 64ULL);\n";
            if (has_blz4) out_ << "        int64_t n_brg = (" << rc_var << " + " << brg_sz << "LL - 1) / " << brg_sz << "LL;\n        WarpAtomic<int64_t> next_brg{0};\n";
            else out_ << "        WarpAtomic<int64_t> next_b{0};\n";
            out_ << "        auto p1 = [&](unsigned tid) {\n"
                 << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * 64ULL;\n";
            emit_hoist_worker_ptrs("            ", false, slot);
            if (has_blz4) {
                for (int32_t ci : bs_it->second) out_ << "            StrLz4Rg s" << slot << "_c" << ci << "_rg;\n";
                for (const auto& sp : blz4_masks) out_ << "            WarpVec<uint8_t> " << sp.var_name << "_v;\n";
                out_ << "            for (;;) {\n                int64_t _bg = next_brg.fetch_add(1, WARP_MO_RELAXED);\n                if (_bg >= n_brg) break;\n                int64_t b_lo = _bg * " << brg_sz << "LL;\n                int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                for (int32_t ci : bs_it->second) out_ << "                s" << slot << "_c" << ci << "_rg.decode_rg(s" << slot << "_c" << ci << "_raw, static_cast<int32_t>(_bg), static_cast<size_t>(b_hi - b_lo));\n";
                for (const auto& sp : blz4_masks) {
                    out_ << "                s" << sp.slot << "_c" << sp.col_index << "_rg.build_contains_mask(" << sp.var_name << "_v, \""
                         << cpp_escape(sp.s1) << "\", " << sp.s1.size() << "U, ";
                    if (sp.s2.empty()) out_ << "nullptr, 0U";
                    else out_ << "\"" << cpp_escape(sp.s2) << "\", " << sp.s2.size() << "U";
                    out_ << ");\n"
                         << "                const uint8_t* __restrict " << sp.var_name << " = " << sp.var_name << "_v.data();\n";
                }
                out_ << "                for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
            } else {
                if (js.build_filter || !js.build_semi_checks.empty()) {
                    out_ << "            size_t est = warp_min<size_t>(2048ULL, static_cast<size_t>((" << rc_var << " / bt) / 128 + 16));\n";
                } else {
                    out_ << "            size_t est = static_cast<size_t>((" << rc_var << " / bt) / 64 + 64);\n";
                }
                out_ << "            for (size_t p = 0; p < 64ULL; ++p) lp[p].reserve(est);\n"
                     << "            for (;;) {\n"
                     << "                int64_t rlo = next_b.fetch_add(65536LL, WARP_MO_RELAXED);\n"
                     << "                if (rlo >= " << rc_var << ") break;\n"
                     << "                int64_t rhi = warp_min<int64_t>(" << rc_var << ", rlo + 65536LL);\n"
                     << "                for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
            }
            std::string ind = "                    ";
            emit_tomb_skip(slot, "r_row", ind);
            if (js.build_filter) {
                bind_blz4_masks();
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                rg_like_masks_.clear();
                for (const auto& s : bs) out_ << ind << s << "\n";
                out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
            }
            emit_build_semi_checks(js, slot, ind);
            if (track_outer && has_bfilt) {
                out_ << ind << "r_matched_" << jid << "[static_cast<size_t>(r_row)].store(0, WARP_MO_RELAXED);\n";
            }
            out_ << ind << "JoinKey_" << jid << " jk{};\n";
            emit_join_key_pack(js.build_keys, js.key_types, "jk", ind, "0", slot, "r_row", "continue;");
            out_ << ind << "uint64_t h = hash_join_key_" << jid << "(jk);\n"
                 << ind << "lp[h >> 58].push_back({h, jk, static_cast<int32_t>(r_row)});\n"
                 << "                }\n            }\n        };\n";
            out_ << "        warp_parallel(bt, p1);\n"
                 << "        WarpAtomic<size_t> next_p{0};\n"
                 << "        auto p2 = [&](unsigned) {\n"
                 << "            for (;;) {\n"
                 << "                size_t pid = next_p.fetch_add(1, WARP_MO_RELAXED);\n"
                 << "                if (pid >= 64ULL) break;\n"
                 << "                size_t cnt = 0;\n"
                 << "                for (unsigned t = 0; t < bt; ++t) cnt += t_parts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
                 << "                auto& pt = jht_" << jid << ".parts[pid];\n"
                 << "                pt.init(cnt, " << (js.use_bloom_filter ? "true" : "false") << ");\n"
                 << "                for (unsigned t = 0; t < bt; ++t) {\n"
                 << "                    auto& vec = t_parts[static_cast<size_t>(t) * 64ULL + pid];\n"
                 << "                    for (const auto& br : vec) pt.insert(br.k, br.h, br.row_id);\n"
                 << (uses_spill_ ? "                    WarpVec<BuildTmp_" + jid + ">().swap(vec);\n"
                                 : "                    vec.clear();\n")
                 << "                }\n"
                 << "                pt.finalize_ptrs();\n"
                 << "            }\n"
                 << "        };\n"
                 << "        warp_parallel(bt, p2);\n"
                 << "    }\n";
        } else if (js.build_filter || !js.build_semi_checks.empty() || slot_has_tombstones(slot)) {
            out_ << "    struct BuildTmp_" << jid << " { JoinKey_" << jid << " k; uint64_t h; int32_t row_id; };\n";
            out_ << "    WarpVec<BuildTmp_" << jid << "> bsurv_" << jid << ";\n";
            out_ << "    bsurv_" << jid << ".reserve(static_cast<size_t>(" << rc_var << " > 1024 ? " << rc_var << " / 4 : " << rc_var << "));\n";
            if (has_blz4) {
                for (int32_t ci : bs_it->second) out_ << "    StrLz4Rg s" << slot << "_c" << ci << "_rg;\n";
                for (const auto& sp : blz4_masks) out_ << "    WarpVec<uint8_t> " << sp.var_name << "_v;\n";
                out_ << "    for (int64_t _bg = 0; _bg * " << brg_sz << "LL < " << rc_var << "; ++_bg) {\n"
                     << "        int64_t b_lo = _bg * " << brg_sz << "LL; int64_t b_hi = warp_min<int64_t>(" << rc_var << ", b_lo + " << brg_sz << "LL);\n";
                for (int32_t ci : bs_it->second) out_ << "        s" << slot << "_c" << ci << "_rg.decode_rg(s" << slot << "_c" << ci << "_raw, static_cast<int32_t>(_bg), static_cast<size_t>(b_hi - b_lo));\n";
                for (const auto& sp : blz4_masks) {
                    out_ << "        s" << sp.slot << "_c" << sp.col_index << "_rg.build_contains_mask(" << sp.var_name << "_v, \""
                         << cpp_escape(sp.s1) << "\", " << sp.s1.size() << "U, ";
                    if (sp.s2.empty()) out_ << "nullptr, 0U";
                    else out_ << "\"" << cpp_escape(sp.s2) << "\", " << sp.s2.size() << "U";
                    out_ << ");\n"
                         << "        const uint8_t* __restrict " << sp.var_name << " = " << sp.var_name << "_v.data();\n";
                }
                out_ << "        for (int64_t r_row = b_lo; r_row < b_hi; ++r_row) {\n";
            } else {
                out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
            }
            std::string ind = has_blz4 ? "            " : "        ";
            emit_tomb_skip(slot, "r_row", ind);
            if (js.build_filter) {
                bind_blz4_masks();
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                rg_like_masks_.clear();
                for (const auto& s : bs) out_ << ind << s << "\n";
                out_ << ind << "if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
            }
            emit_build_semi_checks(js, slot, ind);
            if (track_outer && has_bfilt) {
                out_ << ind << "r_matched_" << jid << "[static_cast<size_t>(r_row)].store(0, WARP_MO_RELAXED);\n";
            }
            out_ << ind << "JoinKey_" << jid << " jk{};\n";
            emit_join_key_pack(js.build_keys, js.key_types, "jk", ind, "0", slot, "r_row", "continue;");
            out_ << ind << "bsurv_" << jid << ".push_back({jk, hash_join_key_" << jid << "(jk), static_cast<int32_t>(r_row)});\n";
            if (has_blz4) out_ << "        }\n    }\n";
            else out_ << "    }\n";
            out_ << "    jht_" << jid << ".init(bsurv_" << jid << ".size(), " << (js.use_bloom_filter ? "true" : "false") << ");\n";
            out_ << "    for (const auto& br : bsurv_" << jid << ") jht_" << jid << ".insert(br.k, br.h, br.row_id);\n";
            out_ << "    jht_" << jid << ".finalize_ptrs();\n";
        } else {
            out_ << "    jht_" << jid << ".init(static_cast<size_t>(" << rc_var << "), " << (js.use_bloom_filter ? "true" : "false") << ");\n";
            out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
            out_ << "        JoinKey_" << jid << " jk{};\n";
            emit_join_key_pack(js.build_keys, js.key_types, "jk", "        ", "0", slot, "r_row", "continue;");
            out_ << "        jht_" << jid << ".insert(jk, hash_join_key_" << jid << "(jk), static_cast<int32_t>(r_row));\n";
            out_ << "    }\n";
            out_ << "    jht_" << jid << ".finalize_ptrs();\n";
        }
        }
    }
    if (use_grace_spill_join()) {
        const auto& js = p_.joins[0];
        bool varlen_k = grace_key_has_varlen();
        bool keep_b_null = (js.join_type == "FULL" || js.join_type == "RIGHT");
        bool keep_p_null = (js.join_type == "LEFT" || js.join_type == "FULL" || js.join_type == "ANTI");
        out_ << "    struct GraceState {\n"
             << "        std::string b_paths[64];\n"
             << "        std::string p_paths[64];\n"
             << "        int64_t b_counts[64] = {};\n"
             << "        int64_t p_counts[64] = {};\n"
             << "        WarpAtomic<size_t> next_p{0};\n"
             << "        WarpAtomic<size_t> sub_seq{64};\n"
             << "        long pid_v = 0;\n"
             << "        uint64_t seq_v = 0;\n"
             << "        ~GraceState() {\n"
             << "            for (size_t p = 0; p < 64ULL; ++p) {\n"
             << "                if (!b_paths[p].empty()) ::unlink(b_paths[p].c_str());\n"
             << "                if (!p_paths[p].empty()) ::unlink(p_paths[p].c_str());\n"
             << "            }\n"
             << "        }\n"
             << "    } grace_st{};\n"
             << "    {\n"
             << "        grace_st.pid_v = static_cast<long>(::getpid());\n"
             << "        grace_st.seq_v = g_spill_seq.fetch_add(1, WARP_MO_RELAXED);\n"
             << "        long pid_v = grace_st.pid_v;\n"
             << "        uint64_t seq_v = grace_st.seq_v;\n"
             << "        int b_fds[64];\n"
             << "        pthread_mutex_t b_mtx[64];\n"
             << "        for (size_t p = 0; p < 64ULL; ++p) {\n"
             << "            b_fds[p] = warp_open_spill_file(\"ghjb\", pid_v, seq_v, p, grace_st.b_paths[p]);\n"
             << "            if (b_fds[p] < 0) warp_report_io_error(\"warpdb: grace join build spill open error\");\n"
             << "            ::pthread_mutex_init(&b_mtx[p], nullptr);\n"
             << "        }\n"
             << "        unsigned bt = static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(static_cast<int64_t>(nthreads), (t_rows[1] + 8191LL) / 8192LL)));\n"
             << "        size_t ghj_b_cap = warp_max<size_t>(16ULL, warp_min<size_t>(2048ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(bt) * 64ULL * (sizeof(GraceRec) + " << (varlen_k ? "64ULL" : "0ULL") << ") + 1ULL)));\n"
             << "        auto flush_gb_buf = [&](size_t p, WarpVec<GraceRec>& bv) -> bool {\n"
             << "            if (bv.empty()) return true;\n"
             << "            ::pthread_mutex_lock(&b_mtx[p]);\n"
             << "            bool _wok = !warp_has_io_error();\n";
        if (varlen_k) {
            out_ << "            if (_wok) { WarpSpillWriter _sw(b_fds[p]); for (const auto& _gr : bv) { if (!grace_write_rec(_sw, _gr)) { _wok = false; break; } } if (_wok && !_sw.flush()) _wok = false; }\n";
        } else {
            out_ << "            if (_wok) _wok = warp_spill_write_all(b_fds[p], bv.data(), bv.size() * sizeof(GraceRec));\n";
        }
        out_ << "            if (_wok) grace_st.b_counts[p] += static_cast<int64_t>(bv.size());\n"
             << "            else warp_report_io_error(\"warpdb: grace join build spill write error\");\n"
             << "            ::pthread_mutex_unlock(&b_mtx[p]);\n"
             << "            bv.clear();\n"
             << "            return _wok;\n"
             << "        };\n"
             << "        auto part_b = [&](unsigned tid) {\n";
        emit_hoist_worker_ptrs("            ", false, 1);
        out_ << "            WarpVec<GraceRec> buf[64];\n"
             << "            for (size_t p = 0; p < 64ULL; ++p) buf[p].reserve(ghj_b_cap);\n"
             << "            int64_t rlo = (t_rows[1] * static_cast<int64_t>(tid)) / static_cast<int64_t>(bt);\n"
             << "            int64_t rhi = (t_rows[1] * static_cast<int64_t>(tid + 1)) / static_cast<int64_t>(bt);\n"
             << "            for (int64_t r_1 = rlo; r_1 < rhi; ++r_1) {\n"
             << "                if ((r_1 & 65535LL) == 0 && (WARP_CANCELLED() || warp_has_io_error())) break;\n";
        emit_tomb_skip(1, "r_1", "                ");
        out_ << "                uint8_t _bnull = 0;\n"
             << "                GraceKey _gk{};\n";
        if (js.build_filter) {
            std::vector<std::string> bf;
            auto [bv, bok] = emit_expr(js.build_filter, bf, "0", "st", "gk", "wr", nullptr, false, 1, "r_1");
            for (const auto& s : bf) out_ << "                " << s << "\n";
            if (keep_b_null) {
                out_ << "                if (!((" << bok << ") && ((" << bv << ") != 0))) _bnull = 1;\n";
            } else {
                out_ << "                if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
            }
        }
        for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
            if (keep_b_null) out_ << "                if (!_bnull) {\n";
            std::vector<std::string> bk;
            auto [kv, kok] = emit_expr(js.build_keys[ki], bk, "0", "st", "gk", "wr", nullptr, false, 1, "r_1");
            for (const auto& s : bk) out_ << "                    " << s << "\n";
            if (kok != "true") {
                if (keep_b_null) {
                    out_ << "                    if (!(" << kok << ")) { _bnull = 1; } else ";
                } else {
                    out_ << "                    if (!(" << kok << ")) continue;\n                    ";
                }
            } else {
                out_ << "                    ";
            }
            if (is_gs_backed(js.key_types[ki])) {
                out_ << "{ _gk.k" << ki << " = " << kv << "; }\n";
            } else {
                out_ << "{ _gk.k" << ki << " = static_cast<" << cpp_type_name(js.key_types[ki]) << ">(" << kv << "); }\n";
            }
            if (keep_b_null) out_ << "                }\n";
        }
        out_ << "                size_t _gp = _bnull ? 0ULL : static_cast<size_t>(grace_hash_key(_gk, 0ULL) >> 58);\n"
             << "                buf[_gp].push_back({_gk, static_cast<int32_t>(r_1), _bnull});\n"
             << "                if (buf[_gp].size() >= ghj_b_cap) { if (!flush_gb_buf(_gp, buf[_gp])) break; }\n"
             << "            }\n"
             << "            for (size_t p = 0; p < 64ULL && !warp_has_io_error(); ++p) (void)flush_gb_buf(p, buf[p]);\n"
             << "        };\n"
             << "        if (!warp_has_io_error()) warp_parallel(bt, part_b);\n"
             << "        for (size_t p = 0; p < 64ULL; ++p) {\n"
             << "            if (b_fds[p] >= 0 && ::close(b_fds[p]) != 0) warp_report_io_error(\"warpdb: grace join build spill close error\");\n"
             << "            ::pthread_mutex_destroy(&b_mtx[p]);\n"
             << "        }\n"
             << "        int p_fds[64];\n"
             << "        pthread_mutex_t p_mtx[64];\n"
             << "        for (size_t p = 0; p < 64ULL; ++p) {\n"
             << "            p_fds[p] = -1;\n"
             << "            ::pthread_mutex_init(&p_mtx[p], nullptr);\n"
             << "            if (!WARP_CANCELLED() && !warp_has_io_error()) {\n"
             << "                p_fds[p] = warp_open_spill_file(\"ghjp\", pid_v, seq_v, p, grace_st.p_paths[p]);\n"
             << "                if (p_fds[p] < 0) warp_report_io_error(\"warpdb: grace join probe spill open error\");\n"
             << "            }\n"
             << "        }\n"
             << "        WarpAtomic<size_t> gp_rg{0};\n"
             << "        size_t ghj_p_cap = warp_max<size_t>(16ULL, warp_min<size_t>(2048ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(bt) * 64ULL * (sizeof(GraceRec) + " << (varlen_k ? "64ULL" : "0ULL") << ") + 1ULL)));\n"
             << "        auto flush_gp_buf = [&](size_t p, WarpVec<GraceRec>& pv) -> bool {\n"
             << "            if (pv.empty()) return true;\n"
             << "            ::pthread_mutex_lock(&p_mtx[p]);\n"
             << "            bool _wok = !warp_has_io_error();\n";
        if (varlen_k) {
            out_ << "            if (_wok) { WarpSpillWriter _sw(p_fds[p]); for (const auto& _gr : pv) { if (!grace_write_rec(_sw, _gr)) { _wok = false; break; } } if (_wok && !_sw.flush()) _wok = false; }\n";
        } else {
            out_ << "            if (_wok) _wok = warp_spill_write_all(p_fds[p], pv.data(), pv.size() * sizeof(GraceRec));\n";
        }
        out_ << "            if (_wok) grace_st.p_counts[p] += static_cast<int64_t>(pv.size());\n"
             << "            else warp_report_io_error(\"warpdb: grace join probe spill write error\");\n"
             << "            ::pthread_mutex_unlock(&p_mtx[p]);\n"
             << "            pv.clear();\n"
             << "            return _wok;\n"
             << "        };\n"
             << "        auto part_p = [&](unsigned) {\n";
        emit_hoist_worker_ptrs("            ", false, 0);
        out_ << "            WarpVec<GraceRec> buf[64];\n"
             << "            for (size_t p = 0; p < 64ULL; ++p) buf[p].reserve(ghj_p_cap);\n"
             << "            for (;;) {\n"
             << "                if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
             << "                size_t pos = gp_rg.fetch_add(1, WARP_MO_RELAXED);\n"
             << "                if (pos >= active_rgs.size()) break;\n"
             << "                int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
             << "                int64_t hi = warp_min(t_rows[0], lo + rg_size);\n"
             << "                for (int64_t i = lo; i < hi; ++i) {\n";
        emit_tomb_skip(0, "i", "                    ");
        if (p_.probe_filter) {
            std::vector<std::string> pf;
            auto [pv, pok] = emit_expr(p_.probe_filter, pf);
            for (const auto& s : pf) out_ << "                    " << s << "\n";
            out_ << "                    if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }
        out_ << "                    uint8_t _pnull = 0;\n"
             << "                    GraceKey _gk{};\n";
        for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
            if (keep_p_null) out_ << "                    if (!_pnull) {\n";
            std::vector<std::string> pk;
            auto [kv, kok] = emit_expr(js.probe_keys[ki], pk);
            for (const auto& s : pk) out_ << "                        " << s << "\n";
            if (kok != "true") {
                if (keep_p_null) {
                    out_ << "                        if (!(" << kok << ")) { _pnull = 1; } else ";
                } else {
                    out_ << "                        if (!(" << kok << ")) continue;\n                        ";
                }
            } else {
                out_ << "                        ";
            }
            if (is_gs_backed(js.key_types[ki])) {
                out_ << "{ _gk.k" << ki << " = " << kv << "; }\n";
            } else {
                out_ << "{ _gk.k" << ki << " = static_cast<" << cpp_type_name(js.key_types[ki]) << ">(" << kv << "); }\n";
            }
            if (keep_p_null) out_ << "                    }\n";
        }
        out_ << "                    size_t _gp = _pnull ? 0ULL : static_cast<size_t>(grace_hash_key(_gk, 0ULL) >> 58);\n"
             << "                    buf[_gp].push_back({_gk, static_cast<int32_t>(i), _pnull});\n"
             << "                    if (buf[_gp].size() >= ghj_p_cap) { if (!flush_gp_buf(_gp, buf[_gp])) break; }\n"
             << "                }\n"
             << "            }\n"
             << "            for (size_t p = 0; p < 64ULL && !warp_has_io_error(); ++p) (void)flush_gp_buf(p, buf[p]);\n"
             << "        };\n"
             << "        if (!WARP_CANCELLED() && !warp_has_io_error()) warp_parallel(bt, part_p);\n"
             << "        for (size_t p = 0; p < 64ULL; ++p) {\n"
             << "            if (p_fds[p] >= 0 && ::close(p_fds[p]) != 0) warp_report_io_error(\"warpdb: grace join probe spill close error\");\n"
             << "            ::pthread_mutex_destroy(&p_mtx[p]);\n"
             << "        }\n"
             << "    }\n";
    }
    if (p_.witness.enabled) {
        emit_witness_pipeline_build();
    }
    if (has_late_build_inverted()) {
        emit_late_build_probe_collect();
    }
}

void Codegen::emit_late_build_probe_collect() {
    size_t lj = p_.joins.size() - 1;
    const auto& ljs = p_.joins[lj];
    out_ << "    " << (uses_spill_ ? "" : "static ") << "LateProbeHashTable lht;\n"
         << "    {\n"
         << "        struct LateRec { uint64_t h; LateProbeTuple t; };\n"
         << "        unsigned bt = static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(static_cast<int64_t>(nthreads), (t_rows[0] + 8191LL) / 8192LL)));\n"
         << "        WarpVec<WarpVec<LateRec>> t_parts(static_cast<size_t>(bt) * 64ULL);\n"
         << "        WarpAtomic<size_t> lb_next_rg{0};\n"
         << "        auto lb_p1 = [&](unsigned tid) {\n"
         << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * 64ULL;\n";
    emit_hoist_worker_ptrs("            ", true);
    emit_hoist_join_views("            ");
    out_ << "            for (size_t p = 0; p < 64ULL; ++p) lp[p].reserve(256);\n"
         << "            for (;;) {\n"
         << "                size_t pos = lb_next_rg.fetch_add(1, WARP_MO_RELAXED);\n"
         << "                if (pos >= active_rgs.size()) break;\n"
         << "                int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
         << "                int64_t hi = warp_min(t_rows[0], lo + rg_size);\n";
    {
        std::string ktype = cpp_type_name(ljs.key_types[0]);
        auto pslots = late_payload_slots();
        std::vector<std::string> cbody;
        auto [lkv, _] = emit_expr(ljs.probe_keys[0], cbody);
        cbody.push_back(ktype + " _lk = static_cast<" + ktype + ">(" + lkv + ");");
        cbody.push_back("uint64_t _lh = warp_mix_i64_raw(static_cast<uint64_t>(_lk));");
        std::string tup = "{_lk";
        for (int32_t s : pslots) {
            if (s == 0) tup += ", static_cast<int32_t>(i)";
            else tup += ", static_cast<int32_t>(r_" + std::to_string(s) + ")";
        }
        tup += "}";
        cbody.push_back("lp[_lh >> 58].push_back({_lh, " + tup + "});");
        late_collecting_ = true;
        hoisted_jviews_ = true;
        if (can_use_prefetch_batch_probe()) {
            emit_prefetch_batch_rg_loop(cbody, "                ");
        } else {
            out_ << "                for (int64_t i = lo; i < hi; ++i) {\n";
            emit_probe_pipeline(cbody, "                    ");
            out_ << "                }\n";
        }
        hoisted_jviews_ = false;
        late_collecting_ = false;
    }
    out_ << "            }\n"
         << "        };\n"
         << "        warp_parallel(bt, lb_p1);\n"
         << "        WarpAtomic<size_t> next_lp{0};\n"
         << "        auto lb_p2 = [&](unsigned) {\n"
         << "            for (;;) {\n"
         << "                size_t pid = next_lp.fetch_add(1, WARP_MO_RELAXED);\n"
         << "                if (pid >= 64ULL) break;\n"
         << "                size_t cnt = 0;\n"
         << "                for (unsigned t = 0; t < bt; ++t) cnt += t_parts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
         << "                auto& pt = lht.parts[pid];\n"
         << "                pt.init(cnt);\n"
         << "                for (unsigned t = 0; t < bt; ++t) {\n"
         << "                    auto& vec = t_parts[static_cast<size_t>(t) * 64ULL + pid];\n"
         << "                    for (const auto& rec : vec) pt.insert(rec.t, rec.h);\n"
         << (uses_spill_ ? "                    WarpVec<LateRec>().swap(vec);\n"
                         : "                    vec.clear();\n")
         << "                }\n"
         << "                pt.finalize_ptrs();\n"
         << "            }\n"
         << "        };\n"
         << "        warp_parallel(bt, lb_p2);\n"
         << "    }\n";
}

void Codegen::emit_witness_pipeline_build() {
    auto active_in = witness_active_inners();
    size_t nc = p_.witness.count_inner_joins.size();
    size_t nw = p_.witness.checks.size();
    out_ << "    WarpVec<WarpVec<WitnessCandRow>> witness_surv_t(nthreads);\n"
         << "    {\n"
         << "        WarpVec<WarpVec<WitnessCandRow>> cand_vecs(nthreads);\n"
         << "        WarpAtomic<size_t> w_next_rg{0};\n"
         << "        auto w_p1 = [&](unsigned tid) {\n"
         << "            auto& cv = cand_vecs[tid];\n";
    emit_hoist_worker_ptrs("            ", true);
    emit_hoist_join_views("            ");
    emit_probe_lz4_decls("            ");
    out_ << "            cv.reserve(4096);\n"
         << "            for (;;) {\n"
         << "                size_t pos = w_next_rg.fetch_add(1, WARP_MO_RELAXED);\n"
         << "                if (pos >= active_rgs.size()) break;\n"
         << "                int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
         << "                int64_t hi = warp_min(t_rows[0], lo + rg_size);\n";
    emit_probe_lz4_decode("                ");
    out_ << "                for (int64_t i = lo; i < hi; ++i) {\n";
    {
        std::vector<std::string> cbody;
        auto [ckv, _1] = emit_expr(p_.witness.cand_key_expr, cbody);
        cbody.push_back("WitnessCandRow wcr{};");
        cbody.push_back("wcr.ckey = static_cast<int64_t>(" + ckv + ");");
        for (size_t w = 0; w < nw; ++w) {
            auto [pv, _2] = emit_expr(p_.witness.checks[w].probe_val, cbody);
            cbody.push_back("wcr.pv_" + std::to_string(w) + " = static_cast<int64_t>(" + pv + ");");
        }
        cbody.push_back("wcr.r0 = static_cast<int32_t>(i);");
        for (int32_t ij : active_in) {
            cbody.push_back("wcr.r_" + std::to_string(ij + 1) + " = static_cast<int32_t>(r_" + std::to_string(ij + 1) + ");");
        }
        cbody.push_back("cv.push_back(wcr);");
        witness_collecting_ = true;
        hoisted_jviews_ = true;
        emit_probe_pipeline(cbody, "                    ");
        hoisted_jviews_ = false;
        witness_collecting_ = false;
    }
    out_ << "                }\n            }\n        };\n"
         << "        warp_parallel(nthreads, w_p1);\n"
         << "        size_t total_cands = 0;\n"
         << "        for (unsigned t = 0; t < nthreads; ++t) total_cands += cand_vecs[t].size();\n"
         << "        if (total_cands > 0) {\n"
         << "            WitnessCandMap wmap;\n"
         << "            struct WKeyRec { uint64_t h; int64_t k; };\n"
         << "            WarpVec<WarpVec<WKeyRec>> kparts(static_cast<size_t>(nthreads) * 64ULL);\n"
         << "            auto w_k1 = [&](unsigned tid) {\n"
         << "                auto* lp = kparts.data() + static_cast<size_t>(tid) * 64ULL;\n"
         << "                for (const auto& cr : cand_vecs[tid]) {\n"
         << "                    uint64_t h = warp_mix_i64_raw(static_cast<uint64_t>(cr.ckey));\n"
         << "                    lp[h >> 58].push_back({h, cr.ckey});\n"
         << "                }\n"
         << "            };\n"
         << "            warp_parallel(nthreads, w_k1);\n"
         << "            WarpAtomic<size_t> next_kp{0};\n"
         << "            auto w_k2 = [&](unsigned) {\n"
         << "                for (;;) {\n"
         << "                    size_t pid = next_kp.fetch_add(1, WARP_MO_RELAXED);\n"
         << "                    if (pid >= 64ULL) break;\n"
         << "                    size_t cnt = 0;\n"
         << "                    for (unsigned t = 0; t < nthreads; ++t) cnt += kparts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
         << "                    auto& pt = wmap.parts[pid];\n"
         << "                    pt.init(cnt);\n"
         << "                    for (unsigned t = 0; t < nthreads; ++t) {\n"
         << "                        auto& vec = kparts[static_cast<size_t>(t) * 64ULL + pid];\n"
         << "                        for (const auto& kr : vec) pt.insert_key(kr.k, kr.h);\n"
         << (uses_spill_ ? "                        WarpVec<WKeyRec>().swap(vec);\n"
                         : "                        vec.clear();\n")
         << "                    }\n"
         << "                }\n"
         << "            };\n"
         << "            warp_parallel(nthreads, w_k2);\n";

    // Pass 2: Parallel 64-row WARP_PREFETCH scan of each count_inner_join (e.g. orders('F') in Q21)
    for (size_t ci = 0; ci < nc; ++ci) {
        int32_t j_idx = p_.witness.count_inner_joins[ci];
        const auto& js = p_.joins[static_cast<size_t>(j_idx)];
        int32_t slot = js.table_slot;
        bool ci_uniq = witness_ci_is_unique(ci);
        out_ << "            {\n"
             << "                auto w_ci = [&](unsigned tid) {\n";
        emit_hoist_worker_ptrs("                    ", false, slot);
        out_ << "                    const auto* __restrict _wparts = wmap.parts;\n"
             << "                    int64_t rlo = (t_rows[" << slot << "] * tid) / nthreads;\n"
             << "                    int64_t rhi = (t_rows[" << slot << "] * (tid + 1)) / nthreads;\n"
             << "                    for (int64_t r_blk = rlo; r_blk < rhi; r_blk += 64) {\n"
             << "                        int64_t r_end = (r_blk + 64 < rhi) ? (r_blk + 64) : rhi;\n"
             << "                        int64_t _bk[64]; uint64_t _bh[64]; int64_t _bn = 0;\n"
             << "                        for (int64_t r_row = r_blk; r_row < r_end; ++r_row) {\n";
        emit_tomb_skip(slot, "r_row", "                            ");
        if (js.build_filter) {
            std::vector<std::string> bs;
            auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
            for (const auto& s : bs) out_ << "                            " << s << "\n";
            out_ << "                            if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
        }
        {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
            for (const auto& s : ks) out_ << "                            " << s << "\n";
            if (kok != "true") out_ << "                            if (!(" << kok << ")) continue;\n";
            out_ << "                            int64_t k = static_cast<int64_t>(" << kv << ");\n"
                 << "                            uint64_t h = warp_mix_i64_raw(static_cast<uint64_t>(k));\n"
                 << "                            const auto& _pt = _wparts[h >> 58];\n"
                 << "                            WARP_PREFETCH(&_pt.bl_ptr[(h >> 16) & _pt.bloom_mask]);\n"
                 << "                            _bk[_bn] = k; _bh[_bn] = h; ++_bn;\n";
        }
        out_ << "                        }\n"
             << "                        int32_t _bm[64]; int64_t _bmn = 0;\n"
             << "                        for (int64_t _q = 0; _q < _bn; ++_q) {\n"
             << "                            const auto& _pt = _wparts[_bh[_q] >> 58];\n"
             << "                            if (!_pt.bloom_may(_bh[_q])) continue;\n"
             << "                            WARP_PREFETCH(&_pt.entries[_bh[_q] & _pt.mask]);\n"
             << "                            _bm[_bmn++] = static_cast<int32_t>(_q);\n"
             << "                        }\n"
             << "                        for (int64_t _qi = 0; _qi < _bmn; ++_qi) {\n"
             << "                            int64_t _q = _bm[_qi];\n"
             << "                            const auto& _pt = _wparts[_bh[_q] >> 58];\n"
             << "                            auto* _e = _pt.find_no_bloom(_bk[_q], _bh[_q]);\n"
             << (ci_uniq ? ("                            if (_e) _e->icnt_" + std::to_string(ci) + " = 1;\n")
                         : ("                            if (_e) _e->icnt_" + std::to_string(ci) + ".fetch_add(1U, WARP_MO_RELAXED);\n"))
             << "                        }\n"
             << "                    }\n"
             << "                };\n"
             << "                warp_parallel(nthreads, w_ci);\n"
             << "            }\n";
    }

    // Pass 3: Group witness checks by (build_table->path, build_key col_index) so l2 + l3 fuse into ONE scan!
    std::vector<std::vector<size_t>> groups;
    for (size_t w = 0; w < nw; ++w) {
        const auto& js = p_.joins[static_cast<size_t>(p_.witness.checks[w].join_idx)];
        bool placed = false;
        if (js.build_keys[0]->kind == ExprIR::Kind::ColRef && !js.build_table->path.empty()) {
            for (auto& grp : groups) {
                const auto& gjs = p_.joins[static_cast<size_t>(p_.witness.checks[grp[0]].join_idx)];
                if (gjs.build_table->path == js.build_table->path &&
                    gjs.build_keys[0]->kind == ExprIR::Kind::ColRef &&
                    gjs.build_keys[0]->col_index == js.build_keys[0]->col_index &&
                    witness_check_is_sorted(grp[0]) == witness_check_is_sorted(w)) {
                    grp.push_back(w);
                    placed = true;
                    break;
                }
            }
        }
        if (!placed) groups.push_back({w});
    }

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& grp = groups[gi];
        const auto& lead_js = p_.joins[static_cast<size_t>(p_.witness.checks[grp[0]].join_idx)];
        int32_t lead_slot = lead_js.table_slot;
        bool sorted_run_scan = witness_check_is_sorted(grp[0]);
        if (sorted_run_scan) {
            int32_t kci = lead_js.build_keys[0]->col_index;
            const auto& kcm = lead_js.build_table->columns[static_cast<size_t>(kci)];
            bool raw_eq = (kcm.phys_encoding == PhysEncoding::RAW || kcm.phys_encoding == PhysEncoding::FOR_U8 ||
                           kcm.phys_encoding == PhysEncoding::FOR_U16 || kcm.phys_encoding == PhysEncoding::FOR_U32);
            std::string raw_arr = "s" + std::to_string(lead_slot) + "_c" + std::to_string(kci);
            std::string kexpr_r = emit_col_load_expr(lead_slot, kci, "r_cur");
            std::string kexpr_rs = emit_col_load_expr(lead_slot, kci, "r_start");
            std::string kexpr_lo = emit_col_load_expr(lead_slot, kci, "rlo");
            std::string kexpr_lo_m1 = emit_col_load_expr(lead_slot, kci, "rlo - 1");
            std::string kexpr_hi = emit_col_load_expr(lead_slot, kci, "rhi");
            std::string kexpr_hi_m1 = emit_col_load_expr(lead_slot, kci, "rhi - 1");
            out_ << "            {\n"
                 << "                auto w_sc_" << gi << " = [&](unsigned tid) {\n";
            emit_hoist_worker_ptrs("                    ", false);
            out_ << "                    const auto* __restrict _wparts = wmap.parts;\n"
                 << "                    int64_t _wn = t_rows[" << lead_slot << "];\n"
                 << "                    int64_t rlo = (_wn * tid) / nthreads;\n"
                 << "                    int64_t rhi = (_wn * (tid + 1)) / nthreads;\n"
                 << "                    if (tid > 0U && rlo > 0 && rlo < _wn) {\n"
                 << "                        int64_t _pk = static_cast<int64_t>(" << kexpr_lo_m1 << ");\n"
                 << "                        while (rlo < _wn && static_cast<int64_t>(" << kexpr_lo << ") == _pk) ++rlo;\n"
                 << "                    }\n"
                 << "                    if (tid + 1U < nthreads && rhi > 0 && rhi < _wn) {\n"
                 << "                        int64_t _pk = static_cast<int64_t>(" << kexpr_hi_m1 << ");\n"
                 << "                        while (rhi < _wn && static_cast<int64_t>(" << kexpr_hi << ") == _pk) ++rhi;\n"
                 << "                    }\n"
                 << "                    int64_t r_cur = rlo;\n"
                 << "                    while (r_cur < rhi) {\n"
                 << "                        int64_t _rs[64], _re[64], _bk[64]; uint64_t _bh[64]; int64_t _bn = 0;\n"
                 << "                        while (r_cur < rhi && _bn < 64) {\n"
                 << "                            int64_t r_start = r_cur;\n";
            if (raw_eq) {
                out_ << "                            auto _rk = " << raw_arr << "[r_cur];\n"
                     << "                            int64_t k = static_cast<int64_t>(" << kexpr_rs << ");\n"
                     << "                            ++r_cur;\n"
                     << "                            while (r_cur < rhi && " << raw_arr << "[r_cur] == _rk) ++r_cur;\n";
            } else {
                out_ << "                            int64_t k = static_cast<int64_t>(" << kexpr_r << ");\n"
                     << "                            ++r_cur;\n"
                     << "                            while (r_cur < rhi && static_cast<int64_t>(" << kexpr_r << ") == k) ++r_cur;\n";
            }
            out_ << "                            uint64_t h = warp_mix_i64_raw(static_cast<uint64_t>(k));\n"
                 << "                            const auto& _pt = _wparts[h >> 58];\n"
                 << "                            WARP_PREFETCH(&_pt.bl_ptr[(h >> 16) & _pt.bloom_mask]);\n"
                 << "                            _rs[_bn] = r_start; _re[_bn] = r_cur; _bk[_bn] = k; _bh[_bn] = h; ++_bn;\n"
                 << "                        }\n"
                 << "                        int _bm[64]; int _bmn = 0;\n"
                 << "                        for (int _q = 0; _q < _bn; ++_q) {\n"
                 << "                            const auto& _pt = _wparts[_bh[_q] >> 58];\n"
                 << "                            if (!_pt.bloom_may(_bh[_q])) continue;\n"
                 << "                            WARP_PREFETCH(&_pt.entries[_bh[_q] & _pt.mask]);\n"
                 << "                            _bm[_bmn++] = _q;\n"
                 << "                        }\n"
                 << "                        for (int _qi = 0; _qi < _bmn; ++_qi) {\n"
                 << "                            int _q = _bm[_qi];\n"
                 << "                            const auto& _pt = _wparts[_bh[_q] >> 58];\n"
                 << "                            auto* _e = _pt.find_no_bloom(_bk[_q], _bh[_q]);\n"
                 << "                            if (!_e) continue;\n";
            for (size_t ci = 0; ci < nc; ++ci) {
                if (witness_ci_is_unique(ci)) {
                    out_ << "                            if (!_e->icnt_" << ci << ") continue;\n";
                } else {
                    out_ << "                            if (_e->icnt_" << ci << ".load(WARP_MO_RELAXED) == 0U) continue;\n";
                }
            }
            for (size_t w : grp) {
                if (witness_val_fits_i32(w)) {
                    out_ << "                            uint8_t _ls_" << w << " = 0; int32_t _lmn_" << w << " = INT32_MAX, _lmx_" << w << " = INT32_MIN;\n";
                } else {
                    out_ << "                            uint8_t _ls_" << w << " = 0; int64_t _lmn_" << w << " = INT64_MAX, _lmx_" << w << " = INT64_MIN;\n";
                }
            }
            out_ << "                            for (int64_t r_row = _rs[_q]; r_row < _re[_q]; ++r_row) {\n";
            emit_tomb_skip(lead_slot, "r_row", "                                ");
            for (size_t w : grp) {
                const auto& ws = p_.witness.checks[w];
                const auto& wjs = p_.joins[static_cast<size_t>(ws.join_idx)];
                int32_t wslot = wjs.table_slot;
                bool i32w = witness_val_fits_i32(w);
                std::string wct = i32w ? "int32_t" : "int64_t";
                std::string ind_w = "                                ";
                if (wjs.build_filter) {
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(wjs.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, wslot, "r_row");
                    out_ << "                                {\n";
                    for (const auto& s : bs) out_ << "                                    " << s << "\n";
                    out_ << "                                    if ((" << bok << ") && ((" << bv << ") != 0)) {\n";
                    ind_w = "                                        ";
                }
                std::vector<std::string> vs;
                auto [vv, vok] = emit_expr(ws.build_val, vs, "0", "st", "gk", "wr", nullptr, false, wslot, "r_row");
                for (const auto& s : vs) out_ << ind_w << s << "\n";
                (void)vok;
                out_ << ind_w << wct << " _wv_" << w << " = static_cast<" << wct << ">(" << vv << ");\n"
                     << ind_w << "_ls_" << w << " = 1; if (_wv_" << w << " < _lmn_" << w << ") _lmn_" << w << " = _wv_" << w << "; if (_wv_" << w << " > _lmx_" << w << ") _lmx_" << w << " = _wv_" << w << ";\n";
                if (wjs.build_filter) {
                    out_ << "                                    }\n                                }\n";
                }
            }
            out_ << "                            }\n";
            for (size_t w : grp) {
                out_ << "                            if (_ls_" << w << ") {\n"
                     << "                                _e->wseen_" << w << " = 1; _e->wmin_" << w << " = _lmn_" << w << "; _e->wmax_" << w << " = _lmx_" << w << ";\n"
                     << "                            }\n";
            }
            out_ << "                        }\n"
                 << "                    }\n"
                 << "                };\n"
                 << "                warp_parallel(nthreads, w_sc_" << gi << ");\n"
                 << "            }\n";
            continue;
        }
        out_ << "            {\n"
             << "                auto w_sc_" << gi << " = [&](unsigned tid) {\n";
        emit_hoist_worker_ptrs("                    ", false);
        out_ << "                    int64_t rlo = (t_rows[" << lead_slot << "] * tid) / nthreads;\n"
             << "                    int64_t rhi = (t_rows[" << lead_slot << "] * (tid + 1)) / nthreads;\n"
             << "                    for (int64_t r_blk = rlo; r_blk < rhi; r_blk += 64) {\n"
             << "                        int64_t r_end = (r_blk + 64 < rhi) ? (r_blk + 64) : rhi;\n"
             << "                        int64_t _br[64]; int64_t _bk[64]; uint64_t _bh[64]; int64_t _bn = 0;\n"
             << "                        for (int64_t r_row = r_blk; r_row < r_end; ++r_row) {\n";
        emit_tomb_skip(lead_slot, "r_row", "                            ");
        if (grp.size() == 1 && lead_js.build_filter) {
            std::vector<std::string> bs;
            auto [bv, bok] = emit_expr(lead_js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, lead_slot, "r_row");
            for (const auto& s : bs) out_ << "                            " << s << "\n";
            out_ << "                            if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
        }
        {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(lead_js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, lead_slot, "r_row");
            for (const auto& s : ks) out_ << "                            " << s << "\n";
            if (kok != "true") out_ << "                            if (!(" << kok << ")) continue;\n";
            out_ << "                            int64_t k = static_cast<int64_t>(" << kv << ");\n"
                 << "                            uint64_t h = warp_mix_i64_raw(static_cast<uint64_t>(k));\n"
                 << "                            const auto& _pt = wmap.parts[h >> 58];\n"
                 << "                            WARP_PREFETCH(&_pt.bl_ptr[(h >> 16) & _pt.bloom_mask]);\n"
                 << "                            _br[_bn] = r_row; _bk[_bn] = k; _bh[_bn] = h; ++_bn;\n";
        }
        out_ << "                        }\n"
             << "                        int32_t _bm[64]; int64_t _bmn = 0;\n"
             << "                        for (int64_t _q = 0; _q < _bn; ++_q) {\n"
             << "                            const auto& _pt = wmap.parts[_bh[_q] >> 58];\n"
             << "                            if (!_pt.bloom_may(_bh[_q])) continue;\n"
             << "                            WARP_PREFETCH(&_pt.entries[_bh[_q] & _pt.mask]);\n"
             << "                            _bm[_bmn++] = static_cast<int32_t>(_q);\n"
             << "                        }\n"
             << "                        for (int64_t _qi = 0; _qi < _bmn; ++_qi) {\n"
             << "                            int64_t _q = _bm[_qi];\n"
             << "                            const auto& _pt = wmap.parts[_bh[_q] >> 58];\n"
             << "                            auto* _e = _pt.find_no_bloom(_bk[_q], _bh[_q]);\n"
             << "                            if (!_e) continue;\n"
             << "                            int64_t r_row = _br[_q];\n";
        for (size_t w : grp) {
            const auto& ws = p_.witness.checks[w];
            const auto& wjs = p_.joins[static_cast<size_t>(ws.join_idx)];
            int32_t wslot = wjs.table_slot;
            std::string ind_w = "                            ";
            if (grp.size() > 1 && wjs.build_filter) {
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(wjs.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, wslot, "r_row");
                out_ << "                            {\n";
                for (const auto& s : bs) out_ << "                                " << s << "\n";
                out_ << "                                if ((" << bok << ") && ((" << bv << ") != 0)) {\n";
                ind_w = "                                    ";
            }
            std::vector<std::string> vs;
            auto [vv, vok] = emit_expr(ws.build_val, vs, "0", "st", "gk", "wr", nullptr, false, wslot, "r_row");
            for (const auto& s : vs) out_ << ind_w << s << "\n";
            (void)vok;
            out_ << ind_w << "int64_t _wv_" << w << " = static_cast<int64_t>(" << vv << ");\n"
                 << ind_w << "if (!_e->wseen_" << w << ".load(WARP_MO_RELAXED)) _e->wseen_" << w << ".store(1U, WARP_MO_RELAXED);\n"
                 << ind_w << "if (_wv_" << w << " < _e->wmin_" << w << ".load(WARP_MO_RELAXED)) WitnessCandMap::atomic_min(_e->wmin_" << w << ", _wv_" << w << ");\n"
                 << ind_w << "if (_wv_" << w << " > _e->wmax_" << w << ".load(WARP_MO_RELAXED)) WitnessCandMap::atomic_max(_e->wmax_" << w << ", _wv_" << w << ");\n";
            if (grp.size() > 1 && wjs.build_filter) {
                out_ << "                                }\n                            }\n";
            }
        }
        out_ << "                        }\n"
             << "                    }\n"
             << "                };\n"
             << "                warp_parallel(nthreads, w_sc_" << gi << ");\n"
             << "            }\n";
    }

    // Pass 4: Filter candidates in parallel using CandMap counts & exact (min, max) witnesses
    out_ << "            auto w_f = [&](unsigned tid) {\n"
         << "                auto& outv = witness_surv_t[tid];\n";
    if (p_.post_join_filter) {
        emit_hoist_worker_ptrs("                ", false);
    }
    out_ << "                for (const auto& cr : cand_vecs[tid]) {\n"
         << "                    uint64_t h = warp_mix_i64_raw(static_cast<uint64_t>(cr.ckey));\n"
         << "                    const auto* _e = wmap.parts[h >> 58].find_no_bloom(cr.ckey, h);\n"
         << "                    if (!_e) continue;\n"
         << "                    uint64_t mult = 1ULL;\n";
    for (size_t ci = 0; ci < nc; ++ci) {
        if (witness_ci_is_unique(ci)) {
            out_ << "                    if (!_e->icnt_" << ci << ") continue;\n";
        } else {
            out_ << "                    { uint32_t _c = _e->icnt_" << ci << ".load(WARP_MO_RELAXED); if (_c == 0U) continue; mult *= _c; }\n";
        }
    }
    for (size_t w = 0; w < nw; ++w) {
        const auto& ws = p_.witness.checks[w];
        if (witness_check_is_sorted(w)) {
            out_ << "                    { bool _has_other = (_e->wseen_" << w << " != 0) && "
                 << "(static_cast<int64_t>(_e->wmin_" << w << ") != cr.pv_" << w
                 << " || static_cast<int64_t>(_e->wmax_" << w << ") != cr.pv_" << w << ");\n"
                 << "                      if (" << (ws.is_anti ? "_has_other" : "!_has_other") << ") continue; }\n";
        } else {
            out_ << "                    { bool _has_other = (_e->wseen_" << w << ".load(WARP_MO_RELAXED) != 0U) && "
                 << "(_e->wmin_" << w << ".load(WARP_MO_RELAXED) != cr.pv_" << w
                 << " || _e->wmax_" << w << ".load(WARP_MO_RELAXED) != cr.pv_" << w << ");\n"
                 << "                      if (" << (ws.is_anti ? "_has_other" : "!_has_other") << ") continue; }\n";
        }
    }
    if (p_.post_join_filter) {
        out_ << "                    [[maybe_unused]] int64_t i = cr.r0;\n";
        for (int32_t ij : active_in) {
            out_ << "                    [[maybe_unused]] int64_t r_" << (ij + 1) << " = cr.r_" << (ij + 1) << ";\n";
        }
        std::vector<std::string> pj;
        auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
        for (const auto& s : pj) out_ << "                    " << s << "\n";
        out_ << "                    if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
    }
    out_ << "                    for (uint64_t _m = 0; _m < mult; ++_m) outv.push_back(cr);\n"
         << "                }\n"
         << "            };\n"
         << "            warp_parallel(nthreads, w_f);\n"
         << "        }\n"
         << "    }\n";
}

void Codegen::emit_probe_pipeline(const std::vector<std::string>& leaf_body, const std::string& ind) {
    if (is_inverted_semi()) {
        for (const auto& s : leaf_body) out_ << ind << s << "\n";
        return;
    }
    emit_tomb_skip(0, "i", ind);
    // Check fast-path fusion for probe_filter + join 0 (Perfect Hash Join or Bloom)
    bool fused_j0 = false;
    if (!p_.joins.empty() && !(witness_collecting_ && join_handled_by_witness(0)) &&
        p_.probe_filter && is_branchless_safe(p_.probe_filter)) {
        const auto& j0 = p_.joins[0];
        if (j0.join_type == "INNER" && j0.perfect_join_range.has_value() && is_branchless_safe(j0.probe_keys[0])) {
            fused_j0 = true;
        } else if (j0.join_type == "INNER" && j0.use_bloom_filter && !j0.perfect_join_range.has_value() && j0.join_type != "CROSS" && j0.join_type != "ASOF") {
            bool all_bl = true;
            for (const auto& pk : j0.probe_keys) if (!is_branchless_safe(pk)) all_bl = false;
            if (all_bl) fused_j0 = true;
        }
    }

    if (!fused_j0 && p_.probe_filter) {
        std::vector<std::string> pf;
        auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
        for (const auto& s : pf) out_ << ind << s << "\n";
        out_ << ind << "if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
    }

    emit_join_level(0, leaf_body, ind, fused_j0);
}

void Codegen::emit_join_level(size_t j, const std::vector<std::string>& leaf_body, const std::string& ind, bool fused_j0) {
    if (witness_collecting_ && j < p_.joins.size() && join_handled_by_witness(j)) {
        emit_join_level(j + 1, leaf_body, ind, false);
        return;
    }
    if (late_collecting_ && j == p_.joins.size() - 1) {
        for (const auto& s : leaf_body) out_ << ind << s << "\n";
        return;
    }
    if (j >= p_.joins.size()) {
        if (!witness_collecting_ && p_.has_unnest && p_.unnest_expr) {
            std::vector<std::string> us;
            auto [uv, uok] = emit_expr(p_.unnest_expr, us);
            for (const auto& s : us) out_ << ind << s << "\n";
            out_ << ind << "if ((" << uok << ") && (" << uv << ").tag == 5) {\n";
            out_ << ind << "    const auto& _u_list = (" << uv << ").elems;\n";
            out_ << ind << "    for (size_t _ui = 0; _ui < _u_list.size(); ++_ui) {\n";
            out_ << ind << "        const WarpNested& _u_elem = _u_list[_ui];\n";
            if (p_.post_join_filter) {
                std::vector<std::string> pj;
                auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
                for (const auto& s : pj) out_ << ind << "        " << s << "\n";
                out_ << ind << "        if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
            }
            for (const auto& s : leaf_body) out_ << ind << "        " << s << "\n";
            out_ << ind << "    }\n";
            out_ << ind << "}\n";
            return;
        }
        if (!witness_collecting_ && p_.post_join_filter) {
            std::vector<std::string> pj;
            auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
            for (const auto& s : pj) out_ << ind << s << "\n";
            out_ << ind << "if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }
        for (const auto& s : leaf_body) out_ << ind << s << "\n";
        return;
    }

    const auto& js = p_.joins[j];
    std::string jid = std::to_string(j);
    std::string rvar = "r_" + std::to_string(js.table_slot);
    std::string ind2 = ind + "    ";

    if (js.join_type == "CROSS") {
        out_ << ind << "for (int64_t " << rvar << " = 0; " << rvar << " < t_rows[" << js.table_slot << "]; ++" << rvar << ") {\n";
        emit_tomb_skip(js.table_slot, rvar, ind2);
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
        return;
    }

    if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
        std::vector<std::string> ts_s;
        auto [tv, tok] = emit_expr(js.asof_probe_expr, ts_s);
        for (const auto& s : ts_s) out_ << ind << s << "\n";
        out_ << ind << "int64_t " << rvar << " = -1;\n";
        if (tok != "true") out_ << ind << "if (" << tok << ") {\n";
        if (js.key_types.empty()) {
            out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
        } else {
            int64_t alo = 0, ahi = 0;
            if (is_dense_asof(js, alo, ahi)) {
                std::vector<std::string> ks;
                auto [kv0, kok0] = emit_expr(js.probe_keys[0], ks);
                for (const auto& s : ks) out_ << ind << "    " << s << "\n";
                if (kok0 != "true") out_ << ind << "    if (" << kok0 << ") " << rvar << " = jht_" << jid << ".find_match(static_cast<int64_t>(" << kv0 << "), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                else out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(static_cast<int64_t>(" << kv0 << "), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
            } else {
                out_ << ind << "    JoinKey_" << jid << " pjk{};\n";
                std::vector<std::string> ks2, kgs;
                for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.probe_keys[ki], ks2);
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks2.push_back("pjk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks2) out_ << ind << "    " << s << "\n";
                if (!kgs.empty()) {
                    out_ << ind << "    if (";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ") " << rvar << " = jht_" << jid << ".find_match(pjk, hash_join_key_" << jid << "(pjk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                } else {
                    out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(pjk, hash_join_key_" << jid << "(pjk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                }
            }
        }
        if (tok != "true") out_ << ind << "}\n";
        if (js.join_type == "ASOF") {
            out_ << ind << "if (" << rvar << " < 0) continue;\n";
        }
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind << s << "\n";
            if (js.join_type == "ASOF") out_ << ind << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            else out_ << ind << "if (" << rvar << " >= 0 && !((" << pjok << ") && ((" << pjv << ") != 0))) " << rvar << " = -1;\n";
        }
        emit_join_level(j + 1, leaf_body, ind, false);
        return;
    }

    // Hash / Perfect Hash lookup -> `_jn_<j>` (or CSR range `_jlo_<j> .. _jhi_<j>`, or 1-load unique/bitset PJ)
    std::string jn = "_jn_" + jid;
    bool is_pj = js.perfect_join_range.has_value();
    bool pj_bitset = is_bitset_only_pj(js);
    bool pj_unique = is_unique_pj(js);
    bool par_jb = is_parallel_join_build(js);
    std::string pj_ref = (hoisted_jviews_ && is_pj) ? ("_jv_" + jid) : ("jht_" + jid);
    std::string jt_ref = par_jb ? ("_jp_" + jid) : pj_ref;
    if (pj_bitset) {
        if (j == 0 && fused_j0) {
            std::vector<std::string> pf, ks;
            auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pf) out_ << ind << s << "\n";
            auto [kv, _2] = emit_expr(js.probe_keys[0], ks, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : ks) out_ << ind << s << "\n";
            out_ << ind << "if ((" << pv << ") == 0) continue;\n";
            out_ << ind << "uint64_t _pu0 = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_0);\n";
            if (js.join_type == "SEMI") out_ << ind << "if (!" << pj_ref << ".bit_contains(_pu0)) continue;\n";
            else out_ << ind << "if (" << pj_ref << ".bit_contains(_pu0)) continue;\n";
        } else {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(js.probe_keys[0], ks);
            for (const auto& s : ks) out_ << ind << s << "\n";
            if (kok != "true") out_ << ind << "uint64_t _pu_" << jid << " = (" << kok << ") ? (static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ")) : kJoinSpan_" << jid << ";\n";
            else out_ << ind << "uint64_t _pu_" << jid << " = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n";
            out_ << ind << "int _pbc_" << jid << " = " << pj_ref << ".bit_contains(_pu_" << jid << ");\n";
            if (js.join_type == "SEMI") out_ << ind << "if (!_pbc_" << jid << ") continue;\n";
            else out_ << ind << "if (_pbc_" << jid << ") continue;\n";
        }
        out_ << ind << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
        emit_join_level(j + 1, leaf_body, ind, false);
        return;
    }
    if (pj_unique) {
        bool id_inner = (js.join_type == "INNER") && is_identity_pj(js);
        if (id_inner) {
            if (j == 0 && fused_j0) {
                std::vector<std::string> pf, ks;
                auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
                for (const auto& s : pf) out_ << ind << s << "\n";
                auto [kv, _2] = emit_expr(js.probe_keys[0], ks, "i", "st", "gk", "wr", nullptr, true);
                for (const auto& s : ks) out_ << ind << s << "\n";
                out_ << ind << "if ((" << pv << ") == 0) continue;\n"
                     << ind << "uint64_t _u_0 = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_0);\n"
                     << ind << "if (!" << pj_ref << ".bit_contains(_u_0)) continue;\n"
                     << ind << "[[maybe_unused]] int64_t " << rvar << " = static_cast<int64_t>(_u_0);\n";
            } else {
                std::vector<std::string> ks;
                auto [kv, kok] = emit_expr(js.probe_keys[0], ks);
                for (const auto& s : ks) out_ << ind << s << "\n";
                if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                out_ << ind << "uint64_t _u_" << jid << " = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n"
                     << ind << "if (!" << pj_ref << ".bit_contains(_u_" << jid << ")) continue;\n"
                     << ind << "[[maybe_unused]] int64_t " << rvar << " = static_cast<int64_t>(_u_" << jid << ");\n";
            }
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind << s << "\n";
                out_ << ind << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            }
            emit_join_level(j + 1, leaf_body, ind, false);
            return;
        }
        if (j == 0 && fused_j0) {
            std::vector<std::string> pf, ks;
            auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pf) out_ << ind << s << "\n";
            auto [kv, _2] = emit_expr(js.probe_keys[0], ks, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : ks) out_ << ind << s << "\n";
            out_ << ind << "if ((" << pv << ") == 0) continue;\n";
            out_ << ind << "int32_t _ur_0 = " << pj_ref << ".find_row(static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_0));\n";
        } else {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(js.probe_keys[0], ks);
            for (const auto& s : ks) out_ << ind << s << "\n";
            if (kok != "true") out_ << ind << "int32_t _ur_" << jid << " = (" << kok << ") ? " << pj_ref << ".find_row(static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ")) : -1;\n";
            else out_ << ind << "int32_t _ur_" << jid << " = " << pj_ref << ".find_row(static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << "));\n";
        }
        if (js.join_type == "INNER") {
            out_ << ind << "if (_ur_" << jid << " < 0) continue;\n";
            out_ << ind << "[[maybe_unused]] int64_t " << rvar << " = _ur_" << jid << ";\n";
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind << s << "\n";
                out_ << ind << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            }
            emit_join_level(j + 1, leaf_body, ind, false);
        } else if (js.join_type == "LEFT") {
            out_ << ind << "[[maybe_unused]] int64_t " << rvar << " = _ur_" << jid << ";\n";
            if (js.post_filter) {
                out_ << ind << "if (" << rvar << " >= 0) {\n";
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind2 << s << "\n";
                out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) " << rvar << " = -1;\n";
                out_ << ind << "}\n";
            }
            emit_join_level(j + 1, leaf_body, ind, false);
        } else { // SEMI or ANTI with post_filter
            out_ << ind << "bool _m" << jid << " = (_ur_" << jid << " >= 0);\n";
            if (js.post_filter) {
                out_ << ind << "if (_m" << jid << ") {\n"
                     << ind2 << "[[maybe_unused]] int64_t " << rvar << " = _ur_" << jid << ";\n";
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind2 << s << "\n";
                out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) _m" << jid << " = false;\n"
                     << ind << "}\n";
            }
            out_ << ind << "if (" << (js.join_type == "SEMI" ? "" : "!") << "_m" << jid << ") {\n"
                 << ind2 << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
        }
        return;
    }
    if (is_pj) {
        if (j == 0 && fused_j0) {
            std::vector<std::string> pf, ks;
            auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pf) out_ << ind << s << "\n";
            auto [kv, _2] = emit_expr(js.probe_keys[0], ks, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : ks) out_ << ind << s << "\n";
            out_ << ind << "if ((" << pv << ") == 0) continue;\n";
            out_ << ind << "uint64_t _pu0 = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_0);\n";
            out_ << ind << "if (!" << pj_ref << ".bit_contains(_pu0)) continue;\n";
            out_ << ind << "uint32_t _jlo_0 = " << pj_ref << ".offsets[_pu0], _jhi_0 = " << pj_ref << ".offsets[_pu0 + 1];\n";
        } else {
            std::vector<std::string> ks;
            auto [kv, kok] = emit_expr(js.probe_keys[0], ks);
            for (const auto& s : ks) out_ << ind << s << "\n";
            if (kok != "true") out_ << ind << "uint64_t _pu_" << jid << " = (" << kok << ") ? (static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ")) : kJoinSpan_" << jid << ";\n";
            else out_ << ind << "uint64_t _pu_" << jid << " = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ")) - static_cast<uint64_t>(kJoinLo_" << jid << ");\n";
            out_ << ind << "int _pbc_" << jid << " = " << pj_ref << ".bit_contains(_pu_" << jid << ");\n";
            out_ << ind << "uint32_t _jlo_" << jid << " = _pbc_" << jid << " ? " << pj_ref << ".offsets[_pu_" << jid << "] : 0U;\n";
            out_ << ind << "uint32_t _jhi_" << jid << " = _pbc_" << jid << " ? " << pj_ref << ".offsets[_pu_" << jid << " + 1] : 0U;\n";
        }
    } else {
        if (j == 0 && fused_j0) {
            std::vector<std::string> pf, ks;
            auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pf) out_ << ind << s << "\n";
            out_ << ind << "int32_t _pf0 = ((" << pv << ") != 0) ? 1 : 0;\n";
            out_ << ind << "JoinKey_0 pjk0{};\n";
            for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                auto [kv, _2] = emit_expr(js.probe_keys[ki], ks, "i", "st", "gk", "wr", nullptr, true);
                std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                ks.push_back("pjk0.k" + std::to_string(ki) + " = " + cv + ";");
            }
            for (const auto& s : ks) out_ << ind << s << "\n";
            out_ << ind << "uint64_t _pjh0 = hash_join_key_0(pjk0);\n";
            if (par_jb) {
                out_ << ind << "const auto& _jp_0 = jht_0.parts[_pjh0 >> 58];\n";
                out_ << ind << "if (!(_pf0 & _jp_0.bloom_may_contain(_pjh0))) continue;\n";
                out_ << ind << "int32_t " << jn << " = _jp_0.find_head_no_bloom(pjk0, _pjh0);\n";
            } else {
                out_ << ind << "if (!(_pf0 & jht_0.bloom_may_contain(_pjh0))) continue;\n";
                out_ << ind << "int32_t " << jn << " = jht_0.find_head_no_bloom(pjk0, _pjh0);\n";
            }
        } else {
            out_ << ind << "JoinKey_" << jid << " pjk_" << jid << "{};\n";
            std::vector<std::string> ks, kgs;
            for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                auto [kv, kok] = emit_expr(js.probe_keys[ki], ks);
                if (kok != "true") kgs.push_back("(" + kok + ")");
                std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                ks.push_back("pjk_" + jid + ".k" + std::to_string(ki) + " = " + cv + ";");
            }
            for (const auto& s : ks) out_ << ind << s << "\n";
            std::string gexpr = "true";
            if (!kgs.empty()) {
                gexpr.clear();
                for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) gexpr += " && "; gexpr += kgs[gi]; }
            }
            if (par_jb) {
                out_ << ind << "uint64_t _pjh_" << jid << " = (" << gexpr << ") ? hash_join_key_" << jid << "(pjk_" << jid << ") : 0ULL;\n";
                out_ << ind << "const auto& _jp_" << jid << " = jht_" << jid << ".parts[_pjh_" << jid << " >> 58];\n";
                out_ << ind << "int32_t " << jn << " = (" << gexpr << ") ? _jp_" << jid << ".find_head(pjk_" << jid << ", _pjh_" << jid << ") : -1;\n";
            } else {
                out_ << ind << "int32_t " << jn << " = (" << gexpr << ") ? jht_" << jid << ".find_head(pjk_" << jid << ", hash_join_key_" << jid << "(pjk_" << jid << ")) : -1;\n";
            }
        }
    }

    std::string r_acc = is_pj ? ".row_ids[" : ".r_ptr[";
    std::string loop_hdr = is_pj
        ? ("for (uint32_t _c" + jid + " = _jlo_" + jid + "; _c" + jid + " < _jhi_" + jid + "; ++_c" + jid + ") {\n")
        : ("for (int32_t _c" + jid + " = " + jn + "; _c" + jid + " >= 0; _c" + jid + " = " + jt_ref + ".n_ptr[_c" + jid + "]) {\n");
    if (js.join_type == "INNER") {
        out_ << ind << loop_hdr;
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << r_acc << "_c" << jid << "];\n";
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind2 << s << "\n";
            out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
    } else if (js.join_type == "RIGHT") {
        out_ << ind << loop_hdr;
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << r_acc << "_c" << jid << "];\n";
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind2 << s << "\n";
            out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        out_ << ind2 << "r_matched_" << jid << "[static_cast<size_t>(" << rvar << ")].store(1, WARP_MO_RELAXED);\n";
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
    } else if (js.join_type == "LEFT" || js.join_type == "FULL") {
        out_ << ind << "bool _m" << jid << " = false;\n";
        out_ << ind << loop_hdr;
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << r_acc << "_c" << jid << "];\n";
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind2 << s << "\n";
            out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        out_ << ind2 << "_m" << jid << " = true;\n";
        if (js.join_type == "FULL") {
            out_ << ind2 << "r_matched_" << jid << "[static_cast<size_t>(" << rvar << ")].store(1, WARP_MO_RELAXED);\n";
        }
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
        out_ << ind << "if (!_m" << jid << ") {\n";
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
    } else if (js.join_type == "SEMI" || js.join_type == "ANTI") {
        out_ << ind << "bool _m" << jid << " = false;\n";
        out_ << ind << loop_hdr;
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << r_acc << "_c" << jid << "];\n";
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind2 << s << "\n";
            out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        out_ << ind2 << "_m" << jid << " = true; break;\n";
        out_ << ind << "}\n";
        out_ << ind << "if (" << (js.join_type == "SEMI" ? "" : "!") << "_m" << jid << ") {\n";
        out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind << "}\n";
    }
}

void Codegen::emit_prefetch_batch_rg_loop(const std::vector<std::string>& body, const std::string& ind) {
    int32_t pk = prefetch_target_join();
    const auto& jp = p_.joins[static_cast<size_t>(pk)];
    std::string jid = std::to_string(pk);
    std::string rvar_pk = "r_" + std::to_string(jp.table_slot);
    std::string ind1 = ind + "    ";
    std::string ind2 = ind + "        ";
    std::string ind3 = ind + "            ";
    std::string ind4 = ind + "                ";
    out_ << ind << "const auto* __restrict _jparts_" << jid << " = jht_" << jid << ".parts;\n"
         << ind << "for (int64_t _ib = lo; _ib < hi; _ib += 64) {\n"
         << ind1 << "int64_t _ie = warp_min<int64_t>(hi, _ib + 64);\n"
         << ind1 << "int64_t _bi[64];\n";
    for (int32_t j = 0; j < pk; ++j) {
        out_ << ind1 << "int32_t _br_" << j << "[64];\n";
    }
    out_ << ind1 << "JoinKey_" << jid << " _bk[64];\n"
         << ind1 << "uint64_t _bh[64];\n"
         << ind1 << "int64_t _bn = 0;\n"
         << ind1 << "for (int64_t i = _ib; i < _ie; ++i) {\n";
    if (p_.probe_filter) {
        std::vector<std::string> pf;
        auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
        for (const auto& s : pf) out_ << ind2 << s << "\n";
        out_ << ind2 << "if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
    }
    for (int32_t j = 0; j < pk; ++j) {
        const auto& jl = p_.joins[static_cast<size_t>(j)];
        std::string ljid = std::to_string(j);
        std::string lref = hoisted_jviews_ ? ("_jv_" + ljid) : ("jht_" + ljid);
        std::string lrvar = "r_" + std::to_string(jl.table_slot);
        std::vector<std::string> lks;
        auto [lkv, lkok] = emit_expr(jl.probe_keys[0], lks);
        for (const auto& s : lks) out_ << ind2 << s << "\n";
        if (is_identity_pj(jl)) {
            if (lkok != "true") out_ << ind2 << "if (!(" << lkok << ")) continue;\n";
            out_ << ind2 << "uint64_t _u_" << ljid << " = static_cast<uint64_t>(static_cast<int64_t>(" << lkv << ")) - static_cast<uint64_t>(kJoinLo_" << ljid << ");\n"
                 << ind2 << "if (!" << lref << ".bit_contains(_u_" << ljid << ")) continue;\n"
                 << ind2 << "int32_t _ur_" << ljid << " = static_cast<int32_t>(_u_" << ljid << ");\n"
                 << ind2 << "[[maybe_unused]] int64_t " << lrvar << " = static_cast<int64_t>(_u_" << ljid << ");\n";
        } else {
            if (lkok != "true") {
                out_ << ind2 << "int32_t _ur_" << ljid << " = (" << lkok << ") ? " << lref
                     << ".find_row(static_cast<uint64_t>(static_cast<int64_t>(" << lkv << ")) - static_cast<uint64_t>(kJoinLo_" << ljid << ")) : -1;\n";
            } else {
                out_ << ind2 << "int32_t _ur_" << ljid << " = " << lref
                     << ".find_row(static_cast<uint64_t>(static_cast<int64_t>(" << lkv << ")) - static_cast<uint64_t>(kJoinLo_" << ljid << "));\n";
            }
            out_ << ind2 << "if (_ur_" << ljid << " < 0) continue;\n"
                 << ind2 << "[[maybe_unused]] int64_t " << lrvar << " = _ur_" << ljid << ";\n";
        }
        if (jl.post_filter) {
            std::vector<std::string> lpjs;
            auto [lpjv, lpjok] = emit_expr(jl.post_filter, lpjs);
            for (const auto& s : lpjs) out_ << ind2 << s << "\n";
            out_ << ind2 << "if (!((" << lpjok << ") && ((" << lpjv << ") != 0))) continue;\n";
        }
    }
    out_ << ind2 << "JoinKey_" << jid << " _pjk{};\n";
    emit_join_key_pack(jp.probe_keys, jp.key_types, "_pjk", ind2, "i", -1, "r_row", "continue;");
    out_ << ind2 << "uint64_t _h = hash_join_key_" << jid << "(_pjk);\n"
         << ind2 << "const auto& _pp = _jparts_" << jid << "[_h >> 58];\n"
         << ind2 << "WARP_PREFETCH(&_pp.bl_ptr[(_h >> 16) & _pp.bloom_mask]);\n"
         << ind2 << "_bi[_bn] = i;\n";
    for (int32_t j = 0; j < pk; ++j) {
        out_ << ind2 << "_br_" << j << "[_bn] = _ur_" << j << ";\n";
    }
    out_ << ind2 << "_bk[_bn] = _pjk;\n"
         << ind2 << "_bh[_bn] = _h;\n"
         << ind2 << "++_bn;\n"
         << ind1 << "}\n"
         << ind1 << "int32_t _bm[64]; int64_t _bmn = 0;\n"
         << ind1 << "for (int64_t _q = 0; _q < _bn; ++_q) {\n"
         << ind2 << "const auto& _pp = _jparts_" << jid << "[_bh[_q] >> 58];\n"
         << ind2 << "if (_pp.bloom_may_contain_on(_bh[_q])) {\n"
         << ind3 << "WARP_PREFETCH(&_pp.b_ptr[_bh[_q] & _pp.mask]);\n"
         << ind3 << "_bm[_bmn++] = static_cast<int32_t>(_q);\n"
         << ind2 << "}\n"
         << ind1 << "}\n"
         << ind1 << "for (int64_t _qi = 0; _qi < _bmn; ++_qi) {\n"
         << ind2 << "int64_t _q = _bm[_qi];\n"
         << ind2 << "[[maybe_unused]] int64_t i = _bi[_q];\n";
    for (int32_t j = 0; j < pk; ++j) {
        out_ << ind2 << "[[maybe_unused]] int64_t r_" << p_.joins[static_cast<size_t>(j)].table_slot << " = _br_" << j << "[_q];\n";
    }
    out_ << ind2 << "const auto& _jp_" << jid << " = _jparts_" << jid << "[_bh[_q] >> 58];\n"
         << ind2 << "int32_t _jn_" << jid << " = _jp_" << jid << ".find_head_no_bloom(_bk[_q], _bh[_q]);\n";
    if (jp.join_type == "INNER") {
        out_ << ind2 << "for (int32_t _c" << jid << " = _jn_" << jid << "; _c" << jid << " >= 0; _c" << jid << " = _jp_" << jid << ".n_ptr[_c" << jid << "]) {\n"
             << ind3 << "[[maybe_unused]] int64_t " << rvar_pk << " = _jp_" << jid << ".r_ptr[_c" << jid << "];\n";
        if (jp.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(jp.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind3 << s << "\n";
            out_ << ind3 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        emit_join_level(static_cast<size_t>(pk + 1), body, ind3, false);
        out_ << ind2 << "}\n";
    } else {
        // SEMI join
        out_ << ind2 << "bool _m" << jid << " = false;\n"
             << ind2 << "for (int32_t _c" << jid << " = _jn_" << jid << "; _c" << jid << " >= 0; _c" << jid << " = _jp_" << jid << ".n_ptr[_c" << jid << "]) {\n"
             << ind3 << "[[maybe_unused]] int64_t " << rvar_pk << " = _jp_" << jid << ".r_ptr[_c" << jid << "];\n";
        if (jp.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(jp.post_filter, pjs);
            for (const auto& s : pjs) out_ << ind3 << s << "\n";
            out_ << ind3 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        out_ << ind3 << "_m" << jid << " = true; break;\n"
             << ind2 << "}\n"
             << ind2 << "if (_m" << jid << ") {\n"
             << ind3 << "[[maybe_unused]] int64_t " << rvar_pk << " = -1;\n";
        emit_join_level(static_cast<size_t>(pk + 1), body, ind3, false);
        out_ << ind2 << "}\n";
    }
    out_ << ind1 << "}\n"
         << ind << "}\n";
}

bool Codegen::try_emit_swar_rg_loop(const std::vector<std::string>& body, const std::string& ind) {
    if (!p_.probe_table->tombstone_file.empty()) return false;
    if (!p_.probe_filter || p_.probe_filter->nullable || !probe_stream_lz4_cols_.empty()) {
        return false;
    }
    bool has_joins = !p_.joins.empty();
    if (has_joins && (p_.witness.enabled || is_inverted_semi() || has_late_build_inverted() || use_grace_spill_join() ||
                      !p_.probe_table || p_.probe_table->num_rows < 1000000LL)) {
        return false;
    }
    // Split probe_filter into AND conjuncts
    std::vector<ExprIRPtr> conjs;
    auto split_and = [&](auto&& self, const ExprIRPtr& e) -> void {
        if (!e) return;
        if (e->kind == ExprIR::Kind::Binary && e->op == "AND") {
            self(self, e->left);
            self(self, e->right);
            return;
        }
        conjs.push_back(e);
    };
    split_and(split_and, p_.probe_filter);

    struct DynBound {
        std::string op; // =, <, <=, >, >=
        ExprIRPtr param;
        PhysEncoding enc = PhysEncoding::RAW;
        int64_t phys_base = 0;
        int32_t phys_scale = 0;
    };
    struct SwarCol {
        int32_t col_index = 0;
        int bits = 8; // 8, 16, or 32
        bool is_signed = false;
        int64_t lo = 0;
        int64_t hi = 255;
        bool has_in = false;
        std::vector<int64_t> in_vals;
        std::vector<DynBound> dyn_bounds;
        bool has_dyn_in = false;
        PhysEncoding dyn_in_enc = PhysEncoding::RAW;
        int64_t dyn_in_base = 0;
        int32_t dyn_in_scale = 0;
        std::vector<ExprIRPtr> dyn_in_exprs;
        bool saw_dyn_lo = false;
        bool saw_dyn_hi = false;
        bool saw_dyn_eq = false;
        bool is_dynamic() const { return !dyn_bounds.empty() || has_dyn_in; }
    };
    auto col_domain = [](int bits, bool is_signed) -> std::pair<int64_t, int64_t> {
        if (bits == 8) return {0LL, 255LL};
        if (bits == 16) return {0LL, 65535LL};
        if (is_signed) return {static_cast<int64_t>(INT32_MIN), static_cast<int64_t>(INT32_MAX)};
        return {0LL, 4294967295LL};
    };
    std::map<int32_t, SwarCol> swar_cols;
    std::vector<ExprIRPtr> residuals;
    bool always_false = false;

    for (const auto& c : conjs) {
        bool absorbed = false;
        if (c->kind == ExprIR::Kind::InList && !c->negated && c->left && c->left->kind == ExprIR::Kind::ColRef &&
            c->left->table_slot == 0 && !c->left->col_has_nulls && !is_gs_backed(c->left->dtype) && c->left->dtype != WarpType::UUID && c->left->dtype != WarpType::INTERVAL && c->left->dtype != WarpType::INET &&
            !c->args.empty() && c->args.size() <= 4) {
            const ColumnMeta* cm = col_meta_for(0, c->left->col_index);
            const bool is_raw_i32 = (cm && cm->phys_encoding == PhysEncoding::RAW &&
                                     (cm->dtype == WarpType::INT32 || cm->dtype == WarpType::DATE32));
            if (cm && !col_is_nullable(cm) &&
                (cm->phys_encoding == PhysEncoding::DICT_U8 || cm->phys_encoding == PhysEncoding::FOR_U8 ||
                 cm->phys_encoding == PhysEncoding::SCALED_U8 || cm->phys_encoding == PhysEncoding::FOR_U32 ||
                 cm->phys_encoding == PhysEncoding::SCALED_I32 || is_raw_i32)) {
                int in_bits = (cm->phys_encoding == PhysEncoding::FOR_U32 || cm->phys_encoding == PhysEncoding::SCALED_I32 || is_raw_i32) ? 32 : 8;
                bool in_signed = (cm->phys_encoding == PhysEncoding::SCALED_I32 || is_raw_i32);
                auto [dom_lo, dom_hi] = col_domain(in_bits, in_signed);
                bool has_param_arg = false;
                bool ok_in = true;
                for (const auto& arg : c->args) {
                    if (!arg || (arg->kind != ExprIR::Kind::Lit && arg->kind != ExprIR::Kind::Param) ||
                        arg->is_null || is_gs_backed(arg->dtype) || arg->dtype == WarpType::UUID || arg->dtype == WarpType::INTERVAL || arg->dtype == WarpType::INET ||
                        !same_temporal_domain(c->left->dtype, arg->dtype)) {
                        ok_in = false;
                        break;
                    }
                    if (arg->kind == ExprIR::Kind::Param) has_param_arg = true;
                    if (cm->phys_encoding == PhysEncoding::DICT_U8) {
                        if (arg->dtype != WarpType::DICT_STRING ||
                            (arg->kind == ExprIR::Kind::Param && (arg->dict_values.empty() || arg->dict_values != c->left->dict_values))) {
                            ok_in = false;
                            break;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::FOR_U8 || cm->phys_encoding == PhysEncoding::FOR_U32) {
                        if (is_float(arg->dtype) || arg->dtype == WarpType::DECIMAL128 ||
                            (!is_decimal(c->left->dtype) ? is_decimal(arg->dtype) : (!is_decimal(arg->dtype) || arg->decimal_scale != c->left->decimal_scale))) {
                            ok_in = false;
                            break;
                        }
                    } else if (is_raw_i32) {
                        if (is_float(arg->dtype) || arg->dtype == WarpType::DECIMAL128 || is_decimal(arg->dtype)) {
                            ok_in = false;
                            break;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::SCALED_I32) {
                        if (cm->phys_scale < 0 || cm->phys_scale > 4) { ok_in = false; break; }
                    }
                }
                if (ok_in && has_param_arg) {
                    auto it = swar_cols.find(c->left->col_index);
                    if (it == swar_cols.end()) {
                        SwarCol sc;
                        sc.col_index = c->left->col_index; sc.bits = in_bits; sc.is_signed = in_signed;
                        sc.lo = dom_lo; sc.hi = dom_hi;
                        swar_cols[c->left->col_index] = std::move(sc);
                        it = swar_cols.find(c->left->col_index);
                    }
                    if (!it->second.has_in && !it->second.has_dyn_in) {
                        it->second.has_dyn_in = true;
                        it->second.dyn_in_enc = cm->phys_encoding;
                        it->second.dyn_in_base = cm->phys_base;
                        it->second.dyn_in_scale = cm->phys_scale;
                        it->second.dyn_in_exprs = c->args;
                        it->second.saw_dyn_eq = true;
                        absorbed = true;
                    }
                } else if (ok_in) {
                    std::vector<int64_t> vals;
                    for (const auto& lit : c->args) {
                        if (cm->phys_encoding == PhysEncoding::DICT_U8) {
                            if (lit->ival >= 0 && lit->ival <= 255) vals.push_back(lit->ival);
                        } else if (cm->phys_encoding == PhysEncoding::FOR_U8 || cm->phys_encoding == PhysEncoding::FOR_U32) {
                            __int128 d = static_cast<__int128>(lit->ival) - static_cast<__int128>(cm->phys_base);
                            if (d >= dom_lo && d <= dom_hi) vals.push_back(static_cast<int64_t>(d));
                        } else if (is_raw_i32) {
                            if (lit->ival >= dom_lo && lit->ival <= dom_hi) vals.push_back(lit->ival);
                        } else if (cm->phys_encoding == PhysEncoding::SCALED_U8) {
                            double lv = is_decimal(lit->dtype)
                                ? (static_cast<double>(lit->i128val) / static_cast<double>(pow10_i128(lit->decimal_scale)))
                                : (is_float(lit->dtype) ? lit->dval : static_cast<double>(lit->ival));
                            if (!std::isfinite(lv)) { ok_in = false; break; }
                            static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                            double p10 = (cm->phys_scale >= 0 && cm->phys_scale <= 4) ? kPow10[cm->phys_scale] : std::pow(10.0, cm->phys_scale);
                            for (int64_t r = 0; r <= 255; ++r) {
                                double dv = (cm->phys_scale == 0) ? static_cast<double>(r) : (static_cast<double>(r) / p10);
                                if (dv == lv) { vals.push_back(r); break; }
                            }
                        } else {
                            // SCALED_I32
                            double lv = is_decimal(lit->dtype)
                                ? (static_cast<double>(lit->i128val) / static_cast<double>(pow10_i128(lit->decimal_scale)))
                                : (is_float(lit->dtype) ? lit->dval : static_cast<double>(lit->ival));
                            if (!std::isfinite(lv) || cm->phys_scale < 0 || cm->phys_scale > 4) { ok_in = false; break; }
                            static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                            double p10 = kPow10[cm->phys_scale];
                            double sc_v = lv * p10;
                            if (std::fabs(sc_v) > 2147483640.0) { ok_in = false; break; }
                            int64_t mid = static_cast<int64_t>(std::llround(sc_v));
                            for (int64_t r = mid - 2; r <= mid + 2; ++r) {
                                if (r < dom_lo || r > dom_hi) continue;
                                double dv = (cm->phys_scale == 0) ? static_cast<double>(r) : (static_cast<double>(r) / p10);
                                if (dv == lv) { vals.push_back(r); break; }
                            }
                        }
                    }
                    if (ok_in) {
                        std::sort(vals.begin(), vals.end());
                        vals.erase(std::unique(vals.begin(), vals.end()), vals.end());
                        auto it = swar_cols.find(c->left->col_index);
                        if (it == swar_cols.end()) {
                            SwarCol sc;
                            sc.col_index = c->left->col_index; sc.bits = in_bits; sc.is_signed = in_signed;
                            sc.lo = dom_lo; sc.hi = dom_hi;
                            swar_cols[c->left->col_index] = std::move(sc);
                            it = swar_cols.find(c->left->col_index);
                        }
                        if (!it->second.has_dyn_in) {
                            if (!it->second.has_in) {
                                it->second.has_in = true;
                                it->second.in_vals = std::move(vals);
                            } else {
                                std::vector<int64_t> inter;
                                std::set_intersection(it->second.in_vals.begin(), it->second.in_vals.end(),
                                                      vals.begin(), vals.end(), std::back_inserter(inter));
                                it->second.in_vals = std::move(inter);
                            }
                            if (it->second.in_vals.empty()) always_false = true;
                            absorbed = true;
                        }
                    }
                }
            }
        }
        if (!absorbed && c->kind == ExprIR::Kind::Binary &&
            (c->op == "=" || c->op == "<" || c->op == "<=" || c->op == ">" || c->op == ">=")) {
            const ExprIRPtr* col_p = nullptr;
            const ExprIRPtr* lit_p = nullptr;
            std::string op = c->op;
            auto is_lit_or_param = [](const ExprIRPtr& e) {
                return e && ((e->kind == ExprIR::Kind::Lit && !e->is_null) || e->kind == ExprIR::Kind::Param);
            };
            if (c->left && c->right && c->left->kind == ExprIR::Kind::ColRef && is_lit_or_param(c->right)) {
                col_p = &c->left; lit_p = &c->right;
            } else if (c->left && c->right && c->right->kind == ExprIR::Kind::ColRef && is_lit_or_param(c->left)) {
                col_p = &c->right; lit_p = &c->left;
                if (op == "<") op = ">";
                else if (op == "<=") op = ">=";
                else if (op == ">") op = "<";
                else if (op == ">=") op = "<=";
            }
            if (col_p && (*col_p)->table_slot == 0 && !(*col_p)->col_has_nulls &&
                !is_gs_backed((*col_p)->dtype) && !is_gs_backed((*lit_p)->dtype) &&
                (*col_p)->dtype != WarpType::UUID && (*lit_p)->dtype != WarpType::UUID &&
                (*col_p)->dtype != WarpType::INTERVAL && (*lit_p)->dtype != WarpType::INTERVAL &&
                (*col_p)->dtype != WarpType::INET && (*lit_p)->dtype != WarpType::INET &&
                same_temporal_domain((*col_p)->dtype, (*lit_p)->dtype)) {
                const ExprIRPtr& ce = *col_p;
                const ExprIRPtr& le = *lit_p;
                const ColumnMeta* cm = col_meta_for(0, ce->col_index);
                if (cm && !col_is_nullable(cm)) {
                    int bits = 0;
                    bool is_signed = false;
                    int64_t min_t = 0;
                    int64_t max_t = 0;
                    int64_t r_lo = 0, r_hi = 0;
                    bool ok_int = false;
                    bool ok_dyn = false;
                    if (le->kind == ExprIR::Kind::Param) {
                        if (cm->phys_encoding == PhysEncoding::FOR_U8 || cm->phys_encoding == PhysEncoding::FOR_U16 ||
                            cm->phys_encoding == PhysEncoding::FOR_U32) {
                            if (!is_float(le->dtype) && le->dtype != WarpType::DECIMAL128 &&
                                (!is_decimal(ce->dtype) ? !is_decimal(le->dtype) : (is_decimal(le->dtype) && le->decimal_scale == ce->decimal_scale))) {
                                bits = (cm->phys_encoding == PhysEncoding::FOR_U8) ? 8 : ((cm->phys_encoding == PhysEncoding::FOR_U16) ? 16 : 32);
                                is_signed = false;
                                auto dom = col_domain(bits, false);
                                min_t = dom.first; max_t = dom.second;
                                ok_dyn = true;
                            }
                        } else if (cm->phys_encoding == PhysEncoding::RAW &&
                                   (cm->dtype == WarpType::INT32 || cm->dtype == WarpType::DATE32)) {
                            if (!is_float(le->dtype) && le->dtype != WarpType::DECIMAL128 && !is_decimal(le->dtype)) {
                                bits = 32; is_signed = true;
                                min_t = static_cast<int64_t>(INT32_MIN);
                                max_t = static_cast<int64_t>(INT32_MAX);
                                ok_dyn = true;
                            }
                        } else if (cm->phys_encoding == PhysEncoding::DICT_U8 && op == "=" &&
                                   le->dtype == WarpType::DICT_STRING && !le->dict_values.empty() && le->dict_values == ce->dict_values) {
                            bits = 8; is_signed = false; min_t = 0LL; max_t = 255LL;
                            ok_dyn = true;
                        } else if (cm->phys_encoding == PhysEncoding::SCALED_U8) {
                            bits = 8; is_signed = false; min_t = 0LL; max_t = 255LL;
                            ok_dyn = true;
                        } else if (cm->phys_encoding == PhysEncoding::SCALED_I32 && cm->phys_scale >= 0 && cm->phys_scale <= 4) {
                            bits = 32; is_signed = true;
                            min_t = static_cast<int64_t>(INT32_MIN);
                            max_t = static_cast<int64_t>(INT32_MAX);
                            ok_dyn = true;
                        }
                        if (ok_dyn) {
                            auto it = swar_cols.find(ce->col_index);
                            if (it == swar_cols.end()) {
                                SwarCol sc;
                                sc.col_index = ce->col_index; sc.bits = bits; sc.is_signed = is_signed;
                                sc.lo = min_t; sc.hi = max_t;
                                swar_cols[ce->col_index] = std::move(sc);
                                it = swar_cols.find(ce->col_index);
                            }
                            it->second.dyn_bounds.push_back(DynBound{op, le, cm->phys_encoding, cm->phys_base, cm->phys_scale});
                            if (op == "=") it->second.saw_dyn_eq = true;
                            else if (op == ">" || op == ">=") it->second.saw_dyn_lo = true;
                            else if (op == "<" || op == "<=") it->second.saw_dyn_hi = true;
                            absorbed = true;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::FOR_U8 || cm->phys_encoding == PhysEncoding::FOR_U16 ||
                        cm->phys_encoding == PhysEncoding::FOR_U32) {
                        if (!is_float(le->dtype) && le->dtype != WarpType::DECIMAL128 &&
                            (!is_decimal(ce->dtype) ? !is_decimal(le->dtype) : (is_decimal(le->dtype) && le->decimal_scale == ce->decimal_scale))) {
                            bits = (cm->phys_encoding == PhysEncoding::FOR_U8) ? 8 : ((cm->phys_encoding == PhysEncoding::FOR_U16) ? 16 : 32);
                            is_signed = false;
                            min_t = 0LL;
                            max_t = (bits == 8) ? 255LL : ((bits == 16) ? 65535LL : 4294967295LL);
                            __int128 diff128 = static_cast<__int128>(le->ival) - static_cast<__int128>(cm->phys_base);
                            int64_t diff = (diff128 < -1) ? -2LL : (diff128 > static_cast<__int128>(max_t) + 1 ? (max_t + 2LL) : static_cast<int64_t>(diff128));
                            r_lo = min_t; r_hi = max_t;
                            if (op == "=") { r_lo = diff; r_hi = diff; }
                            else if (op == "<") { r_hi = diff - 1; }
                            else if (op == "<=") { r_hi = diff; }
                            else if (op == ">") { r_lo = diff + 1; }
                            else if (op == ">=") { r_lo = diff; }
                            ok_int = true;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::RAW &&
                               (cm->dtype == WarpType::INT32 || cm->dtype == WarpType::DATE32)) {
                        if (!is_float(le->dtype) && le->dtype != WarpType::DECIMAL128 && !is_decimal(le->dtype)) {
                            bits = 32;
                            is_signed = true;
                            min_t = static_cast<int64_t>(INT32_MIN);
                            max_t = static_cast<int64_t>(INT32_MAX);
                            int64_t lv = (le->ival < min_t - 1LL) ? (min_t - 2LL)
                                       : ((le->ival > max_t + 1LL) ? (max_t + 2LL) : le->ival);
                            r_lo = min_t; r_hi = max_t;
                            if (op == "=") { r_lo = lv; r_hi = lv; }
                            else if (op == "<") { r_hi = lv - 1; }
                            else if (op == "<=") { r_hi = lv; }
                            else if (op == ">") { r_lo = lv + 1; }
                            else if (op == ">=") { r_lo = lv; }
                            ok_int = true;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::DICT_U8 && op == "=" && le->dtype == WarpType::DICT_STRING) {
                        bits = 8; is_signed = false; min_t = 0LL; max_t = 255LL;
                        r_lo = le->ival; r_hi = le->ival;
                        ok_int = true;
                    } else if (cm->phys_encoding == PhysEncoding::SCALED_U8) {
                        double lv = is_decimal(le->dtype)
                            ? (static_cast<double>(le->i128val) / static_cast<double>(pow10_i128(le->decimal_scale)))
                            : (is_float(le->dtype) ? le->dval : static_cast<double>(le->ival));
                        if (std::isfinite(lv)) {
                            bits = 8; is_signed = false; min_t = 0LL; max_t = 255LL;
                            static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                            double p10 = (cm->phys_scale >= 0 && cm->phys_scale <= 4) ? kPow10[cm->phys_scale] : std::pow(10.0, cm->phys_scale);
                            auto dec = [&](int64_t r) -> double { return (cm->phys_scale == 0) ? static_cast<double>(r) : (static_cast<double>(r) / p10); };
                            auto sat = [&](int64_t r) -> bool {
                                double dv = dec(r);
                                if (op == "=") return dv == lv;
                                if (op == "<") return dv < lv;
                                if (op == "<=") return dv <= lv;
                                if (op == ">") return dv > lv;
                                return dv >= lv;
                            };
                            r_lo = 256; r_hi = -1;
                            for (int64_t r = 0; r <= 255; ++r) {
                                if (sat(r)) {
                                    if (r < r_lo) r_lo = r;
                                    if (r > r_hi) r_hi = r;
                                }
                            }
                            ok_int = true;
                        }
                    } else if (cm->phys_encoding == PhysEncoding::SCALED_I32 && cm->phys_scale >= 0 && cm->phys_scale <= 4) {
                        double lv = is_decimal(le->dtype)
                            ? (static_cast<double>(le->i128val) / static_cast<double>(pow10_i128(le->decimal_scale)))
                            : (is_float(le->dtype) ? le->dval : static_cast<double>(le->ival));
                        static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                        double p10 = kPow10[cm->phys_scale];
                        if (std::isfinite(lv) && std::fabs(lv * p10) <= 2147483640.0) {
                            bits = 32; is_signed = true;
                            min_t = static_cast<int64_t>(INT32_MIN);
                            max_t = static_cast<int64_t>(INT32_MAX);
                            auto dec = [&](int64_t r) -> double { return (cm->phys_scale == 0) ? static_cast<double>(r) : (static_cast<double>(r) / p10); };
                            auto sat = [&](int64_t r) -> bool {
                                double dv = dec(r);
                                if (op == "=") return dv == lv;
                                if (op == "<") return dv < lv;
                                if (op == "<=") return dv <= lv;
                                if (op == ">") return dv > lv;
                                return dv >= lv;
                            };
                            int64_t mid = static_cast<int64_t>(std::llround(lv * p10));
                            if (op == "=") {
                                r_lo = max_t + 1LL; r_hi = min_t - 1LL;
                                for (int64_t r = mid - 2; r <= mid + 2; ++r) {
                                    if (r >= min_t && r <= max_t && sat(r)) {
                                        if (r < r_lo) r_lo = r;
                                        if (r > r_hi) r_hi = r;
                                    }
                                }
                                ok_int = true;
                            } else if (op == "<" || op == "<=") {
                                int64_t best = min_t - 1LL;
                                for (int64_t r = mid - 2; r <= mid + 2; ++r) {
                                    if (r >= min_t && r <= max_t && sat(r)) best = r;
                                }
                                if (best >= min_t && sat(best) && (best == max_t || !sat(best + 1))) {
                                    r_lo = min_t; r_hi = best; ok_int = true;
                                }
                            } else {
                                int64_t best = max_t + 1LL;
                                for (int64_t r = mid + 2; r >= mid - 2; --r) {
                                    if (r >= min_t && r <= max_t && sat(r)) best = r;
                                }
                                if (best <= max_t && sat(best) && (best == min_t || !sat(best - 1))) {
                                    r_lo = best; r_hi = max_t; ok_int = true;
                                }
                            }
                        }
                    }
                    if (ok_int) {
                        auto it = swar_cols.find(ce->col_index);
                        if (it == swar_cols.end()) {
                            SwarCol sc;
                            sc.col_index = ce->col_index; sc.bits = bits; sc.is_signed = is_signed;
                            sc.lo = min_t; sc.hi = max_t;
                            swar_cols[ce->col_index] = std::move(sc);
                            it = swar_cols.find(ce->col_index);
                        }
                        if (r_lo > it->second.lo) it->second.lo = r_lo;
                        if (r_hi < it->second.hi) it->second.hi = r_hi;
                        if (it->second.lo > it->second.hi) always_false = true;
                        absorbed = true;
                    }
                }
            }
        }
        if (!absorbed) residuals.push_back(c);
    }

    for (auto& kv : swar_cols) {
        auto& sc = kv.second;
        if (sc.has_in && !sc.is_dynamic()) {
            std::vector<int64_t> filt;
            for (int64_t v : sc.in_vals) {
                if (v >= sc.lo && v <= sc.hi) filt.push_back(v);
            }
            if (filt.empty()) {
                always_false = true;
            } else if (filt.size() == 1) {
                sc.has_in = false;
                sc.lo = sc.hi = filt[0];
            } else if (filt.back() - filt.front() + 1 == static_cast<int64_t>(filt.size())) {
                sc.has_in = false;
                sc.lo = filt.front();
                sc.hi = filt.back();
            } else {
                sc.in_vals = std::move(filt);
            }
        }
    }

    if (always_false) {
        out_ << ind << "// SWAR predicate contradiction: 0 rows match\n";
        return true;
    }

    std::vector<SwarCol> u8_cols, u16_cols, u32_cols;
    int u8_eq_or_in = 0;
    int u32_selective = 0;
    bool any_dyn = false;
    for (const auto& kv : swar_cols) {
        auto [min_t, max_t] = col_domain(kv.second.bits, kv.second.is_signed);
        if (!kv.second.is_dynamic() && !kv.second.has_in && kv.second.lo <= min_t && kv.second.hi >= max_t) continue;
        if (kv.second.is_dynamic()) any_dyn = true;
        if (kv.second.bits == 8) {
            if (kv.second.has_in || kv.second.has_dyn_in || kv.second.saw_dyn_eq ||
                (!kv.second.is_dynamic() && kv.second.lo == kv.second.hi)) {
                ++u8_eq_or_in;
            }
            u8_cols.push_back(kv.second);
        } else if (kv.second.bits == 16) {
            u16_cols.push_back(kv.second);
        } else {
            bool has_lo = kv.second.lo > min_t || kv.second.saw_dyn_lo;
            bool has_hi = kv.second.hi < max_t || kv.second.saw_dyn_hi;
            if (kv.second.has_in || kv.second.has_dyn_in || kv.second.saw_dyn_eq ||
                (!kv.second.is_dynamic() && kv.second.lo == kv.second.hi) ||
                (has_lo && has_hi)) {
                ++u32_selective;
            }
            u32_cols.push_back(kv.second);
        }
    }
    if (u8_cols.empty() && u16_cols.empty() && u32_cols.empty()) return false;
    if (u8_cols.empty() && u16_cols.empty()) {
        if (has_joins && u32_selective < 1) return false;
        if (!has_joins && u32_selective < 1 && u32_cols.size() < 2) return false;
    } else if (has_joins && u32_selective < 1 && (!u16_cols.empty() || u8_cols.size() < 2 || u8_eq_or_in < 1)) {
        return false;
    }

    std::string ind1 = ind + "    ";
    std::string ind2 = ind + "        ";
    auto splat16_u8_expr = [](const std::string& v) {
        std::string s = "wv16u8{";
        for (int k = 0; k < 16; ++k) { if (k) s += ","; s += v; }
        return s + "}";
    };
    auto splat8_u16_expr = [](const std::string& v) {
        std::string s = "wv8u16{";
        for (int k = 0; k < 8; ++k) { if (k) s += ","; s += v; }
        return s + "}";
    };
    auto splat4_u32_expr = [](const std::string& v) {
        return "wv4u32{" + v + "," + v + "," + v + "," + v + "}";
    };
    auto splat16_u8 = [&](int64_t val) { return splat16_u8_expr("uint8_t(" + std::to_string(val) + "U)"); };
    auto splat8_u16 = [&](int64_t val) { return splat8_u16_expr("uint16_t(" + std::to_string(val) + "U)"); };
    auto splat4_u32 = [&](uint32_t val) { return splat4_u32_expr("uint32_t(" + std::to_string(val) + "U)"); };
    auto splat4_i32 = [](int32_t val) {
        std::string v = (val == INT32_MIN) ? "int32_t(-2147483647 - 1)" : ("int32_t(" + std::to_string(val) + ")");
        return "wv4i32{" + v + "," + v + "," + v + "," + v + "}";
    };
    auto op_to_kind = [](const std::string& op) -> int {
        if (op == "=") return 0;
        if (op == "<") return 1;
        if (op == "<=") return 2;
        if (op == ">") return 3;
        return 4;
    };
    auto emit_dyn_range_prologue = [&](const SwarCol& sc, const std::string& pfx) {
        auto [min_t, max_t] = col_domain(sc.bits, sc.is_signed);
        out_ << ind1 << "int64_t " << pfx << "_dlo = " << cpp_i64_lit(sc.lo) << ", " << pfx << "_dhi = " << cpp_i64_lit(sc.hi) << ";\n";
        for (size_t bi = 0; bi < sc.dyn_bounds.size(); ++bi) {
            const auto& db = sc.dyn_bounds[bi];
            std::string pv = "param_" + std::to_string(db.param->param_index);
            if (db.enc == PhysEncoding::SCALED_U8 || db.enc == PhysEncoding::SCALED_I32) {
                static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                double p10 = (db.phys_scale >= 0 && db.phys_scale <= 4) ? kPow10[db.phys_scale] : std::pow(10.0, db.phys_scale);
                std::string lv_expr = to_double_expr(db.param, pv);
                out_ << ind1 << "{ int64_t _rlo = 0, _rhi = 0; warp_scaled_cmp_bounds(" << lv_expr << ", "
                     << cpp_double_lit(p10) << ", " << cpp_i64_lit(min_t) << ", " << cpp_i64_lit(max_t) << ", "
                     << op_to_kind(db.op) << ", _rlo, _rhi); "
                     << "if (_rlo > " << pfx << "_dlo) " << pfx << "_dlo = _rlo; "
                     << "if (_rhi < " << pfx << "_dhi) " << pfx << "_dhi = _rhi; }\n";
            } else {
                out_ << ind1 << "{ ";
                if (db.enc == PhysEncoding::FOR_U8 || db.enc == PhysEncoding::FOR_U16 || db.enc == PhysEncoding::FOR_U32) {
                    out_ << "__int128 _dd = static_cast<__int128>(" << pv << ") - static_cast<__int128>(" << cpp_i64_lit(db.phys_base) << "); "
                         << "int64_t _dv = (_dd < " << cpp_i64_lit(min_t - 1LL) << ") ? " << cpp_i64_lit(min_t - 2LL)
                         << " : ((_dd > " << cpp_i64_lit(max_t + 1LL) << ") ? " << cpp_i64_lit(max_t + 2LL) << " : static_cast<int64_t>(_dd)); ";
                } else {
                    out_ << "int64_t _dd = static_cast<int64_t>(" << pv << "); "
                         << "int64_t _dv = (_dd < " << cpp_i64_lit(min_t - 1LL) << ") ? " << cpp_i64_lit(min_t - 2LL)
                         << " : ((_dd > " << cpp_i64_lit(max_t + 1LL) << ") ? " << cpp_i64_lit(max_t + 2LL) << " : _dd); ";
                }
                if (db.op == "=") {
                    out_ << "if (_dv > " << pfx << "_dlo) " << pfx << "_dlo = _dv; if (_dv < " << pfx << "_dhi) " << pfx << "_dhi = _dv; }\n";
                } else if (db.op == "<") {
                    out_ << "if (_dv - 1LL < " << pfx << "_dhi) " << pfx << "_dhi = _dv - 1LL; }\n";
                } else if (db.op == "<=") {
                    out_ << "if (_dv < " << pfx << "_dhi) " << pfx << "_dhi = _dv; }\n";
                } else if (db.op == ">") {
                    out_ << "if (_dv + 1LL > " << pfx << "_dlo) " << pfx << "_dlo = _dv + 1LL; }\n";
                } else {
                    out_ << "if (_dv > " << pfx << "_dlo) " << pfx << "_dlo = _dv; }\n";
                }
            }
        }
        out_ << ind1 << "if (" << pfx << "_dlo > " << pfx << "_dhi) _swar_live = false;\n";
    };
    auto emit_dyn_in_prologue = [&](const SwarCol& sc, const std::string& pfx) {
        auto [min_t, max_t] = col_domain(sc.bits, sc.is_signed);
        const char* uty = (sc.bits == 8) ? "uint8_t" : "uint32_t";
        out_ << ind1 << uty << " " << pfx << "_inv[4] = {}; int " << pfx << "_inn = 0;\n";
        for (size_t k = 0; k < sc.dyn_in_exprs.size(); ++k) {
            const auto& arg = sc.dyn_in_exprs[k];
            std::string val_s = (arg->kind == ExprIR::Kind::Param)
                ? ("param_" + std::to_string(arg->param_index))
                : cpp_lit(*arg);
            out_ << ind1 << "{ ";
            if (sc.dyn_in_enc == PhysEncoding::SCALED_U8 || sc.dyn_in_enc == PhysEncoding::SCALED_I32) {
                static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
                double p10 = (sc.dyn_in_scale >= 0 && sc.dyn_in_scale <= 4) ? kPow10[sc.dyn_in_scale] : std::pow(10.0, sc.dyn_in_scale);
                out_ << "int64_t _ilo = 0, _ihi = 0; warp_scaled_cmp_bounds(" << to_double_expr(arg, val_s) << ", "
                     << cpp_double_lit(p10) << ", " << cpp_i64_lit(min_t) << ", " << cpp_i64_lit(max_t) << ", 0, _ilo, _ihi); "
                     << "if (_ilo <= _ihi && _ilo >= " << pfx << "_dlo && _ilo <= " << pfx << "_dhi) "
                     << pfx << "_inv[" << pfx << "_inn++] = static_cast<" << uty << ">(_ilo); }\n";
            } else if (sc.dyn_in_enc == PhysEncoding::FOR_U8 || sc.dyn_in_enc == PhysEncoding::FOR_U32) {
                out_ << "__int128 _id = static_cast<__int128>(" << val_s << ") - static_cast<__int128>(" << cpp_i64_lit(sc.dyn_in_base) << "); "
                     << "if (_id >= static_cast<__int128>(" << pfx << "_dlo) && _id <= static_cast<__int128>(" << pfx << "_dhi)) "
                     << pfx << "_inv[" << pfx << "_inn++] = static_cast<" << uty << ">(static_cast<int64_t>(_id)); }\n";
            } else {
                out_ << "int64_t _id = static_cast<int64_t>(" << val_s << "); "
                     << "if (_id >= " << pfx << "_dlo && _id <= " << pfx << "_dhi) "
                     << pfx << "_inv[" << pfx << "_inn++] = static_cast<" << uty << ">("
                     << (sc.is_signed ? "static_cast<int32_t>(_id)" : "_id") << "); }\n";
            }
        }
        out_ << ind1 << "if (" << pfx << "_inn == 0) _swar_live = false;\n"
             << ind1 << "else { for (int _ik = " << pfx << "_inn; _ik < " << sc.dyn_in_exprs.size() << "; ++_ik) "
             << pfx << "_inv[_ik] = " << pfx << "_inv[0]; }\n";
    };

    auto dyn_mode = [&](const SwarCol& sc) -> int {
        // 0: general [lo, hi] via (v - lo) <= sp; 1: eq only (v == eq); 2: hi only (v <= hi); 3: lo only (v >= lo)
        if (sc.has_in || sc.has_dyn_in) return 0;
        auto [min_t, max_t] = col_domain(sc.bits, sc.is_signed);
        if (sc.saw_dyn_eq && !sc.saw_dyn_lo && !sc.saw_dyn_hi && sc.lo <= min_t && sc.hi >= max_t && sc.dyn_bounds.size() == 1) return 1;
        if (!sc.is_signed && !sc.saw_dyn_lo && !sc.saw_dyn_eq && sc.lo <= min_t) return 2;
        if (!sc.is_signed && !sc.saw_dyn_hi && !sc.saw_dyn_eq && sc.hi >= max_t) return 3;
        return 0;
    };

    out_ << ind << "{\n";
    if (any_dyn) out_ << ind1 << "bool _swar_live = true;\n";
    if (!u8_cols.empty()) {
        out_ << ind1 << "typedef uint8_t wv16u8 __attribute__((vector_size(16), aligned(1)));\n";
        for (size_t ui = 0; ui < u8_cols.size(); ++ui) {
            const auto& sc = u8_cols[ui];
            std::string pfx = "_v8c" + std::to_string(ui);
            if (sc.is_dynamic()) {
                emit_dyn_range_prologue(sc, pfx);
                if (sc.has_dyn_in) {
                    emit_dyn_in_prologue(sc, pfx);
                    for (size_t k = 0; k < sc.dyn_in_exprs.size(); ++k) {
                        out_ << ind1 << "const wv16u8 " << pfx << "_" << k << " = "
                             << splat16_u8_expr(pfx + "_inv[" + std::to_string(k) + "]") << ";\n";
                    }
                } else if (sc.has_in) {
                    out_ << ind1 << "uint8_t " << pfx << "_inv[4] = {}; int " << pfx << "_inn = 0;\n";
                    for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                        out_ << ind1 << "if (" << sc.in_vals[k] << "LL >= " << pfx << "_dlo && " << sc.in_vals[k] << "LL <= " << pfx << "_dhi) "
                             << pfx << "_inv[" << pfx << "_inn++] = uint8_t(" << sc.in_vals[k] << "U);\n";
                    }
                    out_ << ind1 << "if (" << pfx << "_inn == 0) _swar_live = false;\n"
                         << ind1 << "else { for (int _ik = " << pfx << "_inn; _ik < " << sc.in_vals.size() << "; ++_ik) "
                         << pfx << "_inv[_ik] = " << pfx << "_inv[0]; }\n";
                    for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                        out_ << ind1 << "const wv16u8 " << pfx << "_" << k << " = "
                             << splat16_u8_expr(pfx + "_inv[" + std::to_string(k) + "]") << ";\n";
                    }
                } else {
                    int dm = dyn_mode(sc);
                    if (dm == 1) {
                        out_ << ind1 << "const uint8_t " << pfx << "_s_eq = _swar_live ? static_cast<uint8_t>(" << pfx << "_dlo) : uint8_t(0U);\n"
                             << ind1 << "const wv16u8 " << pfx << "_eq = " << splat16_u8_expr(pfx + "_s_eq") << ";\n";
                    } else if (dm == 2) {
                        out_ << ind1 << "const uint8_t " << pfx << "_s_hi = _swar_live ? static_cast<uint8_t>(" << pfx << "_dhi) : uint8_t(0U);\n"
                             << ind1 << "const wv16u8 " << pfx << "_hi = " << splat16_u8_expr(pfx + "_s_hi") << ";\n";
                    } else if (dm == 3) {
                        out_ << ind1 << "const uint8_t " << pfx << "_s_lo = _swar_live ? static_cast<uint8_t>(" << pfx << "_dlo) : uint8_t(0U);\n"
                             << ind1 << "const wv16u8 " << pfx << "_lo = " << splat16_u8_expr(pfx + "_s_lo") << ";\n";
                    } else {
                        out_ << ind1 << "const uint8_t " << pfx << "_s_lo = _swar_live ? static_cast<uint8_t>(" << pfx << "_dlo) : uint8_t(0U);\n"
                             << ind1 << "const uint8_t " << pfx << "_s_sp = _swar_live ? static_cast<uint8_t>(" << pfx << "_dhi - " << pfx << "_dlo) : uint8_t(0U);\n"
                             << ind1 << "const wv16u8 " << pfx << "_lo = " << splat16_u8_expr(pfx + "_s_lo") << ";\n"
                             << ind1 << "const wv16u8 " << pfx << "_sp = " << splat16_u8_expr(pfx + "_s_sp") << ";\n";
                    }
                }
            } else if (sc.has_in) {
                for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                    out_ << ind1 << "const wv16u8 " << pfx << "_" << k << " = " << splat16_u8(sc.in_vals[k]) << ";\n";
                }
            } else if (sc.lo == sc.hi) {
                out_ << ind1 << "const wv16u8 " << pfx << "_eq = " << splat16_u8(sc.lo) << ";\n";
            } else if (sc.lo == 0) {
                out_ << ind1 << "const wv16u8 " << pfx << "_hi = " << splat16_u8(sc.hi) << ";\n";
            } else if (sc.hi == 255) {
                out_ << ind1 << "const wv16u8 " << pfx << "_lo = " << splat16_u8(sc.lo) << ";\n";
            } else {
                out_ << ind1 << "const wv16u8 " << pfx << "_lo = " << splat16_u8(sc.lo) << ";\n"
                     << ind1 << "const wv16u8 " << pfx << "_sp = " << splat16_u8(sc.hi - sc.lo) << ";\n";
            }
        }
    }
    if (!u16_cols.empty()) {
        out_ << ind1 << "typedef uint16_t wv8u16 __attribute__((vector_size(16), aligned(2)));\n";
        for (size_t ui = 0; ui < u16_cols.size(); ++ui) {
            const auto& sc = u16_cols[ui];
            std::string pfx = "_v16c" + std::to_string(ui);
            if (sc.is_dynamic()) {
                emit_dyn_range_prologue(sc, pfx);
                int dm = dyn_mode(sc);
                if (dm == 1) {
                    out_ << ind1 << "const uint16_t " << pfx << "_s_eq = _swar_live ? static_cast<uint16_t>(" << pfx << "_dlo) : uint16_t(0U);\n"
                         << ind1 << "const wv8u16 " << pfx << "_eq = " << splat8_u16_expr(pfx + "_s_eq") << ";\n";
                } else if (dm == 2) {
                    out_ << ind1 << "const uint16_t " << pfx << "_s_hi = _swar_live ? static_cast<uint16_t>(" << pfx << "_dhi) : uint16_t(0U);\n"
                         << ind1 << "const wv8u16 " << pfx << "_hi = " << splat8_u16_expr(pfx + "_s_hi") << ";\n";
                } else if (dm == 3) {
                    out_ << ind1 << "const uint16_t " << pfx << "_s_lo = _swar_live ? static_cast<uint16_t>(" << pfx << "_dlo) : uint16_t(0U);\n"
                         << ind1 << "const wv8u16 " << pfx << "_lo = " << splat8_u16_expr(pfx + "_s_lo") << ";\n";
                } else {
                    out_ << ind1 << "const uint16_t " << pfx << "_s_lo = _swar_live ? static_cast<uint16_t>(" << pfx << "_dlo) : uint16_t(0U);\n"
                         << ind1 << "const uint16_t " << pfx << "_s_sp = _swar_live ? static_cast<uint16_t>(" << pfx << "_dhi - " << pfx << "_dlo) : uint16_t(0U);\n"
                         << ind1 << "const wv8u16 " << pfx << "_lo = " << splat8_u16_expr(pfx + "_s_lo") << ";\n"
                         << ind1 << "const wv8u16 " << pfx << "_sp = " << splat8_u16_expr(pfx + "_s_sp") << ";\n";
                }
            } else if (sc.lo == sc.hi) {
                out_ << ind1 << "const wv8u16 " << pfx << "_eq = " << splat8_u16(sc.lo) << ";\n";
            } else if (sc.lo == 0) {
                out_ << ind1 << "const wv8u16 " << pfx << "_hi = " << splat8_u16(sc.hi) << ";\n";
            } else if (sc.hi == 65535) {
                out_ << ind1 << "const wv8u16 " << pfx << "_lo = " << splat8_u16(sc.lo) << ";\n";
            } else {
                out_ << ind1 << "const wv8u16 " << pfx << "_lo = " << splat8_u16(sc.lo) << ";\n"
                     << ind1 << "const wv8u16 " << pfx << "_sp = " << splat8_u16(sc.hi - sc.lo) << ";\n";
            }
        }
    }
    if (!u32_cols.empty()) {
        out_ << ind1 << "typedef uint32_t wv4u32 __attribute__((vector_size(16), aligned(4)));\n"
             << ind1 << "typedef int32_t wv4i32 __attribute__((vector_size(16), aligned(4)));\n";
        for (size_t ui = 0; ui < u32_cols.size(); ++ui) {
            const auto& sc = u32_cols[ui];
            auto [min_t, max_t] = col_domain(32, sc.is_signed);
            std::string pfx = "_v32c" + std::to_string(ui);
            if (sc.is_dynamic()) {
                emit_dyn_range_prologue(sc, pfx);
                if (sc.has_dyn_in) {
                    emit_dyn_in_prologue(sc, pfx);
                    for (size_t k = 0; k < sc.dyn_in_exprs.size(); ++k) {
                        out_ << ind1 << "const wv4u32 " << pfx << "_" << k << " = "
                             << splat4_u32_expr(pfx + "_inv[" + std::to_string(k) + "]") << ";\n";
                    }
                } else if (sc.has_in) {
                    out_ << ind1 << "uint32_t " << pfx << "_inv[4] = {}; int " << pfx << "_inn = 0;\n";
                    for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                        out_ << ind1 << "if (" << cpp_i64_lit(sc.in_vals[k]) << " >= " << pfx << "_dlo && " << cpp_i64_lit(sc.in_vals[k]) << " <= " << pfx << "_dhi) "
                             << pfx << "_inv[" << pfx << "_inn++] = uint32_t(" << static_cast<uint32_t>(sc.in_vals[k]) << "U);\n";
                    }
                    out_ << ind1 << "if (" << pfx << "_inn == 0) _swar_live = false;\n"
                         << ind1 << "else { for (int _ik = " << pfx << "_inn; _ik < " << sc.in_vals.size() << "; ++_ik) "
                         << pfx << "_inv[_ik] = " << pfx << "_inv[0]; }\n";
                    for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                        out_ << ind1 << "const wv4u32 " << pfx << "_" << k << " = "
                             << splat4_u32_expr(pfx + "_inv[" + std::to_string(k) + "]") << ";\n";
                    }
                } else {
                    int dm = dyn_mode(sc);
                    std::string lo_cast = sc.is_signed
                        ? ("static_cast<uint32_t>(static_cast<int32_t>(" + pfx + "_dlo))")
                        : ("static_cast<uint32_t>(" + pfx + "_dlo)");
                    if (dm == 1) {
                        out_ << ind1 << "const uint32_t " << pfx << "_s_eq = _swar_live ? " << lo_cast << " : 0U;\n"
                             << ind1 << "const wv4u32 " << pfx << "_eq = " << splat4_u32_expr(pfx + "_s_eq") << ";\n";
                    } else if (dm == 2) {
                        out_ << ind1 << "const uint32_t " << pfx << "_s_hi = _swar_live ? static_cast<uint32_t>(" << pfx << "_dhi) : 0U;\n"
                             << ind1 << "const wv4u32 " << pfx << "_hi = " << splat4_u32_expr(pfx + "_s_hi") << ";\n";
                    } else if (dm == 3) {
                        out_ << ind1 << "const uint32_t " << pfx << "_s_lo = _swar_live ? static_cast<uint32_t>(" << pfx << "_dlo) : 0U;\n"
                             << ind1 << "const wv4u32 " << pfx << "_lo = " << splat4_u32_expr(pfx + "_s_lo") << ";\n";
                    } else {
                        out_ << ind1 << "const uint32_t " << pfx << "_s_lo = _swar_live ? " << lo_cast << " : 0U;\n"
                             << ind1 << "const uint32_t " << pfx << "_s_sp = _swar_live ? static_cast<uint32_t>(static_cast<uint64_t>(" << pfx << "_dhi - " << pfx << "_dlo)) : 0U;\n"
                             << ind1 << "const wv4u32 " << pfx << "_lo = " << splat4_u32_expr(pfx + "_s_lo") << ";\n"
                             << ind1 << "const wv4u32 " << pfx << "_sp = " << splat4_u32_expr(pfx + "_s_sp") << ";\n";
                    }
                }
            } else if (sc.has_in) {
                for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                    out_ << ind1 << "const wv4u32 " << pfx << "_" << k << " = "
                         << splat4_u32(static_cast<uint32_t>(sc.in_vals[k])) << ";\n";
                }
            } else if (sc.lo == sc.hi) {
                out_ << ind1 << "const wv4u32 " << pfx << "_eq = "
                     << splat4_u32(static_cast<uint32_t>(sc.lo)) << ";\n";
            } else if (sc.lo <= min_t) {
                if (sc.is_signed) out_ << ind1 << "const wv4i32 " << pfx << "_hi = " << splat4_i32(static_cast<int32_t>(sc.hi)) << ";\n";
                else out_ << ind1 << "const wv4u32 " << pfx << "_hi = " << splat4_u32(static_cast<uint32_t>(sc.hi)) << ";\n";
            } else if (sc.hi >= max_t) {
                if (sc.is_signed) out_ << ind1 << "const wv4i32 " << pfx << "_lo = " << splat4_i32(static_cast<int32_t>(sc.lo)) << ";\n";
                else out_ << ind1 << "const wv4u32 " << pfx << "_lo = " << splat4_u32(static_cast<uint32_t>(sc.lo)) << ";\n";
            } else {
                // Overflow-free unsigned bias shift handles signed & unsigned closed intervals identically.
                uint32_t lo_u = static_cast<uint32_t>(sc.lo);
                uint32_t sp_u = static_cast<uint32_t>(static_cast<uint64_t>(sc.hi - sc.lo));
                out_ << ind1 << "const wv4u32 " << pfx << "_lo = " << splat4_u32(lo_u) << ";\n"
                     << ind1 << "const wv4u32 " << pfx << "_sp = " << splat4_u32(sp_u) << ";\n";
            }
        }
    }
    out_ << ind1 << "int64_t _sb = " << (any_dyn ? "(_swar_live ? lo : hi)" : "lo") << ";\n"
         << ind1 << "for (; _sb + 16 <= hi; _sb += 16) {\n";
    std::string ind3 = ind2 + "    ";
    bool has_u8 = !u8_cols.empty();
    bool has_u16 = !u16_cols.empty();
    bool has_u32 = !u32_cols.empty();
    if (has_u8) {
        auto emit_u8_pred = [&](size_t ui, const SwarCol& sc, const std::string& vname) {
            std::string pfx = "_v8c" + std::to_string(ui);
            if (sc.has_dyn_in) {
                std::string expr = "(";
                for (size_t k = 0; k < sc.dyn_in_exprs.size(); ++k) {
                    if (k) expr += " | ";
                    expr += "(" + vname + " == " + pfx + "_" + std::to_string(k) + ")";
                }
                return expr + ")";
            }
            if (sc.has_in) {
                std::string expr = "(";
                for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                    if (k) expr += " | ";
                    expr += "(" + vname + " == " + pfx + "_" + std::to_string(k) + ")";
                }
                return expr + ")";
            }
            if (sc.is_dynamic()) {
                int dm = dyn_mode(sc);
                if (dm == 1) return "(" + vname + " == " + pfx + "_eq)";
                if (dm == 2) return "(" + vname + " <= " + pfx + "_hi)";
                if (dm == 3) return "(" + vname + " >= " + pfx + "_lo)";
                return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
            }
            if (sc.lo == sc.hi) return "(" + vname + " == " + pfx + "_eq)";
            if (sc.lo == 0) return "(" + vname + " <= " + pfx + "_hi)";
            if (sc.hi == 255) return "(" + vname + " >= " + pfx + "_lo)";
            return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
        };
        for (size_t ui = 0; ui < u8_cols.size(); ++ui) {
            std::string cn = "s0_c" + std::to_string(u8_cols[ui].col_index);
            std::string vn = "_v8_" + std::to_string(ui);
            out_ << ind2 << "wv16u8 " << vn << "; warp_memcpy(&" << vn << ", " << cn << " + _sb, 16);\n";
            if (ui == 0) out_ << ind2 << "auto _vm8 = " << emit_u8_pred(ui, u8_cols[ui], vn) << ";\n";
            else out_ << ind2 << "_vm8 = _vm8 & " << emit_u8_pred(ui, u8_cols[ui], vn) << ";\n";
        }
        out_ << ind2 << "uint64_t _m0, _m1; warp_memcpy(&_m0, &_vm8, 8); warp_memcpy(&_m1, reinterpret_cast<const char*>(&_vm8) + 8, 8);\n"
             << ind2 << "if ((_m0 | _m1) == 0ULL) continue;\n"
             << ind2 << "uint32_t _smask = static_cast<uint32_t>(((_m0 & 0x8080808080808080ULL) * 0x0002040810204081ULL) >> 56) | "
             << "static_cast<uint32_t>((((_m1 & 0x8080808080808080ULL) * 0x0002040810204081ULL) >> 56) << 8);\n";
    }
    if (has_u16) {
        auto emit_u16_pred = [&](size_t ui, const SwarCol& sc, const std::string& vname) {
            std::string pfx = "_v16c" + std::to_string(ui);
            if (sc.is_dynamic()) {
                int dm = dyn_mode(sc);
                if (dm == 1) return "(" + vname + " == " + pfx + "_eq)";
                if (dm == 2) return "(" + vname + " <= " + pfx + "_hi)";
                if (dm == 3) return "(" + vname + " >= " + pfx + "_lo)";
                return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
            }
            if (sc.lo == sc.hi) return "(" + vname + " == " + pfx + "_eq)";
            if (sc.lo == 0) return "(" + vname + " <= " + pfx + "_hi)";
            if (sc.hi == 65535) return "(" + vname + " >= " + pfx + "_lo)";
            return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
        };
        for (size_t ui = 0; ui < u16_cols.size(); ++ui) {
            std::string cn = "s0_c" + std::to_string(u16_cols[ui].col_index);
            std::string va = "_va_" + std::to_string(ui);
            std::string vb = "_vb_" + std::to_string(ui);
            out_ << ind2 << "wv8u16 " << va << ", " << vb << "; warp_memcpy(&" << va << ", " << cn << " + _sb, 16); warp_memcpy(&" << vb << ", " << cn << " + _sb + 8, 16);\n";
            if (ui == 0) {
                out_ << ind2 << "auto _vm16_0 = " << emit_u16_pred(ui, u16_cols[ui], va) << ";\n"
                     << ind2 << "auto _vm16_1 = " << emit_u16_pred(ui, u16_cols[ui], vb) << ";\n";
            } else {
                out_ << ind2 << "_vm16_0 = _vm16_0 & " << emit_u16_pred(ui, u16_cols[ui], va) << ";\n"
                     << ind2 << "_vm16_1 = _vm16_1 & " << emit_u16_pred(ui, u16_cols[ui], vb) << ";\n";
            }
        }
        out_ << ind2 << "uint64_t _a0, _a1, _b0, _b1;\n"
             << ind2 << "warp_memcpy(&_a0, &_vm16_0, 8); warp_memcpy(&_a1, reinterpret_cast<const char*>(&_vm16_0) + 8, 8);\n"
             << ind2 << "warp_memcpy(&_b0, &_vm16_1, 8); warp_memcpy(&_b1, reinterpret_cast<const char*>(&_vm16_1) + 8, 8);\n"
             << ind2 << "if ((_a0 | _a1 | _b0 | _b1) == 0ULL) continue;\n"
             << ind2 << "uint32_t _m16 = static_cast<uint32_t>(((_a0 & 0x8000800080008000ULL) * 0x0000200040008001ULL) >> 60) | "
             << "static_cast<uint32_t>((((_a1 & 0x8000800080008000ULL) * 0x0000200040008001ULL) >> 60) << 4) | "
             << "static_cast<uint32_t>((((_b0 & 0x8000800080008000ULL) * 0x0000200040008001ULL) >> 60) << 8) | "
             << "static_cast<uint32_t>((((_b1 & 0x8000800080008000ULL) * 0x0000200040008001ULL) >> 60) << 12);\n";
        if (has_u8) {
            out_ << ind2 << "_smask &= _m16;\n"
                 << ind2 << "if (!_smask) continue;\n";
        } else {
            out_ << ind2 << "uint32_t _smask = _m16;\n";
        }
    }
    if (has_u32) {
        auto u32_uses_signed_vec = [&](const SwarCol& sc) -> bool {
            if (sc.is_dynamic()) return false;
            if (!sc.is_signed || sc.has_in || sc.lo == sc.hi) return false;
            auto [min_t, max_t] = col_domain(32, true);
            return (sc.lo <= min_t || sc.hi >= max_t);
        };
        auto emit_u32_pred = [&](size_t ui, const SwarCol& sc, const std::string& vname) {
            std::string pfx = "_v32c" + std::to_string(ui);
            auto [min_t, max_t] = col_domain(32, sc.is_signed);
            if (sc.has_dyn_in) {
                std::string expr = "(";
                for (size_t k = 0; k < sc.dyn_in_exprs.size(); ++k) {
                    if (k) expr += " | ";
                    expr += "(" + vname + " == " + pfx + "_" + std::to_string(k) + ")";
                }
                return expr + ")";
            }
            if (sc.has_in) {
                std::string expr = "(";
                for (size_t k = 0; k < sc.in_vals.size(); ++k) {
                    if (k) expr += " | ";
                    expr += "(" + vname + " == " + pfx + "_" + std::to_string(k) + ")";
                }
                return expr + ")";
            }
            if (sc.is_dynamic()) {
                int dm = dyn_mode(sc);
                if (dm == 1) return "(" + vname + " == " + pfx + "_eq)";
                if (dm == 2) return "(" + vname + " <= " + pfx + "_hi)";
                if (dm == 3) return "(" + vname + " >= " + pfx + "_lo)";
                return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
            }
            if (sc.lo == sc.hi) return "(" + vname + " == " + pfx + "_eq)";
            if (sc.lo <= min_t) return "(" + vname + " <= " + pfx + "_hi)";
            if (sc.hi >= max_t) return "(" + vname + " >= " + pfx + "_lo)";
            return "((" + vname + " - " + pfx + "_lo) <= " + pfx + "_sp)";
        };
        for (size_t ui = 0; ui < u32_cols.size(); ++ui) {
            const auto& sc = u32_cols[ui];
            std::string cn = "s0_c" + std::to_string(sc.col_index);
            const char* vty = u32_uses_signed_vec(sc) ? "wv4i32" : "wv4u32";
            std::string v0 = "_v32a_" + std::to_string(ui);
            std::string v1 = "_v32b_" + std::to_string(ui);
            std::string v2 = "_v32c_" + std::to_string(ui);
            std::string v3 = "_v32d_" + std::to_string(ui);
            out_ << ind2 << vty << " " << v0 << ", " << v1 << ", " << v2 << ", " << v3 << "; "
                 << "warp_memcpy(&" << v0 << ", " << cn << " + _sb, 16); "
                 << "warp_memcpy(&" << v1 << ", " << cn << " + _sb + 4, 16); "
                 << "warp_memcpy(&" << v2 << ", " << cn << " + _sb + 8, 16); "
                 << "warp_memcpy(&" << v3 << ", " << cn << " + _sb + 12, 16);\n";
            if (ui == 0) {
                out_ << ind2 << "wv4i32 _vm32_0 = " << emit_u32_pred(ui, sc, v0) << ";\n"
                     << ind2 << "wv4i32 _vm32_1 = " << emit_u32_pred(ui, sc, v1) << ";\n"
                     << ind2 << "wv4i32 _vm32_2 = " << emit_u32_pred(ui, sc, v2) << ";\n"
                     << ind2 << "wv4i32 _vm32_3 = " << emit_u32_pred(ui, sc, v3) << ";\n";
            } else {
                out_ << ind2 << "_vm32_0 = _vm32_0 & " << emit_u32_pred(ui, sc, v0) << ";\n"
                     << ind2 << "_vm32_1 = _vm32_1 & " << emit_u32_pred(ui, sc, v1) << ";\n"
                     << ind2 << "_vm32_2 = _vm32_2 & " << emit_u32_pred(ui, sc, v2) << ";\n"
                     << ind2 << "_vm32_3 = _vm32_3 & " << emit_u32_pred(ui, sc, v3) << ";\n";
            }
        }
        out_ << ind2 << "uint64_t _q0, _q1, _q2, _q3, _q4, _q5, _q6, _q7;\n"
             << ind2 << "warp_memcpy(&_q0, &_vm32_0, 8); warp_memcpy(&_q1, reinterpret_cast<const char*>(&_vm32_0) + 8, 8);\n"
             << ind2 << "warp_memcpy(&_q2, &_vm32_1, 8); warp_memcpy(&_q3, reinterpret_cast<const char*>(&_vm32_1) + 8, 8);\n"
             << ind2 << "warp_memcpy(&_q4, &_vm32_2, 8); warp_memcpy(&_q5, reinterpret_cast<const char*>(&_vm32_2) + 8, 8);\n"
             << ind2 << "warp_memcpy(&_q6, &_vm32_3, 8); warp_memcpy(&_q7, reinterpret_cast<const char*>(&_vm32_3) + 8, 8);\n"
             << ind2 << "if ((_q0 | _q1 | _q2 | _q3 | _q4 | _q5 | _q6 | _q7) == 0ULL) continue;\n"
             << ind2 << "uint32_t _m32 = "
             << "static_cast<uint32_t>((_q0 & 1ULL) | ((_q0 >> 31) & 2ULL) | ((_q1 & 1ULL) << 2) | (((_q1 >> 31) & 2ULL) << 2)) | "
             << "(static_cast<uint32_t>((_q2 & 1ULL) | ((_q2 >> 31) & 2ULL) | ((_q3 & 1ULL) << 2) | (((_q3 >> 31) & 2ULL) << 2)) << 4) | "
             << "(static_cast<uint32_t>((_q4 & 1ULL) | ((_q4 >> 31) & 2ULL) | ((_q5 & 1ULL) << 2) | (((_q5 >> 31) & 2ULL) << 2)) << 8) | "
             << "(static_cast<uint32_t>((_q6 & 1ULL) | ((_q6 >> 31) & 2ULL) | ((_q7 & 1ULL) << 2) | (((_q7 >> 31) & 2ULL) << 2)) << 12);\n";
        if (has_u8 || has_u16) {
            out_ << ind2 << "_smask &= _m32;\n"
                 << ind2 << "if (!_smask) continue;\n";
        } else {
            out_ << ind2 << "uint32_t _smask = _m32;\n";
        }
    }
    out_ << ind2 << "while (_smask) {\n"
         << ind3 << "int _sl = __builtin_ctz(_smask);\n"
         << ind3 << "_smask &= (_smask - 1U);\n"
         << ind3 << "int64_t i = _sb + _sl;\n";
    for (const auto& rc : residuals) {
        std::vector<std::string> rs;
        auto [rv, rok] = emit_expr(rc, rs, "i", "st", "gk", "wr", nullptr, is_branchless_safe(rc));
        for (const auto& s : rs) out_ << ind3 << s << "\n";
        out_ << ind3 << "if (!((" << rok << ") && ((" << rv << ") != 0))) continue;\n";
    }
    emit_join_level(0, body, ind3, false);
    out_ << ind2 << "}\n"
         << ind1 << "}\n"
         << ind1 << "for (int64_t i = _sb; i < hi; ++i) {\n";
    emit_probe_pipeline(body, ind2);
    out_ << ind1 << "}\n"
         << ind << "}\n";
    return true;
}

void Codegen::emit_morsel_scan(
    const std::vector<std::string>& body,
    bool bind_rg_out_vec,
    const std::vector<std::string>& morsel_init,
    const std::vector<std::string>& morsel_flush,
    const std::vector<std::string>& outer_hoist) {
    if (use_grace_spill_join()) {
        const auto& js = p_.joins[0];
        bool varlen_k = grace_key_has_varlen();
        bool is_left = (js.join_type == "LEFT");
        bool is_full = (js.join_type == "FULL");
        bool is_right = (js.join_type == "RIGHT");
        bool is_semi = (js.join_type == "SEMI");
        bool is_anti = (js.join_type == "ANTI");
        bool emit_unmatched_p = (is_left || is_full || is_anti);
        bool emit_unmatched_b = (is_full || is_right);
        if (bind_rg_out_vec) out_ << "        auto& out_vec = rg_rows[tid];\n";
        emit_hoist_join_views("        ");
        out_ << "        unsigned g_max_t = static_cast<unsigned>(warp_max<uint64_t>(1ULL, warp_min<uint64_t>(nthreads, g_mem_limit / (16ULL * 1024ULL * 1024ULL) + 1ULL)));\n"
             << "        if (tid >= g_max_t) return;\n"
             << "        struct GraceTask { std::string bp; std::string pp; int64_t bc; int64_t pc; int depth; uint64_t salt; };\n"
             << "        struct GraceStackGuard {\n"
             << "            WarpVec<GraceTask> q;\n"
             << "            ~GraceStackGuard() { for (const auto& t : q) { if (!t.bp.empty()) ::unlink(t.bp.c_str()); if (!t.pp.empty()) ::unlink(t.pp.c_str()); } }\n"
             << "        } gstack{};\n";
        if (!varlen_k) {
            out_ << "        size_t pchunk_n = warp_max<size_t>(512ULL, warp_min<size_t>(16384ULL, (g_mem_limit / 16ULL) / (static_cast<size_t>(g_max_t) * sizeof(GraceRec) + 1ULL)));\n"
                 << "        WarpVec<GraceRec> pchunk(pchunk_n);\n";
        }
        out_ << "        auto cleanup_task = [](GraceTask& t) { if (!t.bp.empty()) { ::unlink(t.bp.c_str()); t.bp.clear(); } if (!t.pp.empty()) { ::unlink(t.pp.c_str()); t.pp.clear(); } };\n"
             << "        for (;;) {\n"
             << "            if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
             << "            if (gstack.q.empty()) {\n"
             << "                size_t pid = grace_st.next_p.fetch_add(1, WARP_MO_RELAXED);\n"
             << "                if (pid >= 64ULL) break;\n"
             << "                GraceTask t0{std::move(grace_st.b_paths[pid]), std::move(grace_st.p_paths[pid]), grace_st.b_counts[pid], grace_st.p_counts[pid], 0, 0ULL};\n"
             << "                grace_st.b_paths[pid].clear(); grace_st.p_paths[pid].clear();\n"
             << "                gstack.q.push_back(std::move(t0));\n"
             << "            }\n"
             << "            GraceTask task = std::move(gstack.q.back());\n"
             << "            gstack.q.pop_back();\n"
             << "            int64_t bc = task.bc;\n"
             << "            int64_t pc = task.pc;\n"
             << "            if ((pc == 0 && " << (emit_unmatched_b ? "false" : "true") << ") || (bc == 0 && " << ((emit_unmatched_p || emit_unmatched_b) ? "false" : "true") << ") || (pc == 0 && bc == 0)) {\n"
             << "                cleanup_task(task);\n"
             << "                continue;\n"
             << "            }\n"
             << "            // Recursive 16-way salted sub-partitioning when key skew inflates a partition beyond budget\n"
             << "            if (bc > 4096LL && task.depth < 3 && static_cast<uint64_t>(bc) * (sizeof(GraceRec) + 24ULL) > g_mem_limit / 4ULL) {\n"
             << "                uint64_t nsalt = (static_cast<uint64_t>(task.depth) + 1ULL) * 0x9E3779B97F4A7C15ULL;\n"
             << "                size_t sbase = grace_st.sub_seq.fetch_add(16ULL, WARP_MO_RELAXED);\n"
             << "                std::string sb_p[16], sp_p[16];\n"
             << "                int sb_fd[16], sp_fd[16];\n"
             << "                int64_t sb_c[16] = {}, sp_c[16] = {};\n"
             << "                bool sub_ok = true;\n"
             << "                for (size_t s = 0; s < 16ULL; ++s) {\n"
             << "                    sb_fd[s] = warp_open_spill_file(\"ghjb\", grace_st.pid_v, grace_st.seq_v, sbase + s, sb_p[s]);\n"
             << "                    sp_fd[s] = warp_open_spill_file(\"ghjp\", grace_st.pid_v, grace_st.seq_v, sbase + s, sp_p[s]);\n"
             << "                    if (sb_fd[s] < 0 || sp_fd[s] < 0) sub_ok = false;\n"
             << "                }\n"
             << "                if (!sub_ok) {\n"
             << "                    for (size_t s = 0; s < 16ULL; ++s) { if (sb_fd[s] >= 0) ::close(sb_fd[s]); if (sp_fd[s] >= 0) ::close(sp_fd[s]); if (!sb_p[s].empty()) ::unlink(sb_p[s].c_str()); if (!sp_p[s].empty()) ::unlink(sp_p[s].c_str()); }\n"
             << "                    cleanup_task(task);\n"
             << "                    warp_report_io_error(\"warpdb: grace join sub-partition open error\");\n"
             << "                    break;\n"
             << "                }\n"
             << "                auto repart_file = [&](const std::string& in_p, int64_t expect_n, int out_fds[16], int64_t out_cnts[16]) -> bool {\n"
             << "                    if (expect_n <= 0) return true;\n"
             << "                    int ifd = ::open(in_p.c_str(), O_RDONLY);\n"
             << "                    if (ifd < 0) return false;\n"
             << "                    WarpVec<WarpSpillWriter> ws; ws.reserve(16);\n"
             << "                    for (size_t s = 0; s < 16ULL; ++s) ws.emplace_back(out_fds[s], 4096ULL);\n"
             << "                    int64_t seen = 0;\n"
             << "                    bool rok = true;\n";
        if (varlen_k) {
            out_ << "                    GSArena _rp_arena;\n"
                 << "                    WarpSpillReader ird(ifd, 16384ULL);\n"
                 << "                    while (rok) {\n"
                 << "                        int hm = ird.has_more();\n"
                 << "                        if (hm <= 0) { if (hm < 0) rok = false; break; }\n"
                 << "                        GraceRec _gr{};\n"
                 << "                        if (!grace_read_rec(ird, _gr, &_rp_arena)) { rok = false; break; }\n"
                 << "                        size_t _sp = _gr.is_null ? 0ULL : static_cast<size_t>((grace_hash_key(_gr.key, nsalt) >> 60) & 15ULL);\n"
                 << "                        if (!grace_write_rec(ws[_sp], _gr)) { rok = false; break; }\n"
                 << "                        out_cnts[_sp]++; seen++;\n"
                 << "                        if ((seen & 1023LL) == 0LL) _rp_arena.reset();\n"
                 << "                    }\n";
        } else {
            out_ << "                    WarpVec<GraceRec> rtmp(1024);\n"
                 << "                    while (rok) {\n"
                 << "                        size_t got = 0;\n"
                 << "                        if (!warp_spill_read_some_checked(ifd, rtmp.data(), rtmp.size() * sizeof(GraceRec), got) || (got % sizeof(GraceRec)) != 0) { rok = false; break; }\n"
                 << "                        size_t rn = got / sizeof(GraceRec);\n"
                 << "                        if (rn == 0) break;\n"
                 << "                        for (size_t k = 0; k < rn; ++k) {\n"
                 << "                            size_t _sp = rtmp[k].is_null ? 0ULL : static_cast<size_t>((grace_hash_key(rtmp[k].key, nsalt) >> 60) & 15ULL);\n"
                 << "                            if (!ws[_sp].write_pod(rtmp[k])) { rok = false; break; }\n"
                 << "                            out_cnts[_sp]++; seen++;\n"
                 << "                        }\n"
                 << "                    }\n";
        }
        out_ << "                    ::close(ifd);\n"
             << "                    for (size_t s = 0; s < 16ULL; ++s) if (!ws[s].flush()) rok = false;\n"
             << "                    return rok && (seen == expect_n);\n"
             << "                };\n"
             << "                bool ok_b = repart_file(task.bp, bc, sb_fd, sb_c);\n"
             << "                bool ok_p = ok_b && repart_file(task.pp, pc, sp_fd, sp_c);\n"
             << "                for (size_t s = 0; s < 16ULL; ++s) {\n"
             << "                    if (::close(sb_fd[s]) != 0) ok_p = false;\n"
             << "                    if (::close(sp_fd[s]) != 0) ok_p = false;\n"
             << "                }\n"
             << "                cleanup_task(task);\n"
             << "                if (!ok_p) {\n"
             << "                    for (size_t s = 0; s < 16ULL; ++s) { ::unlink(sb_p[s].c_str()); ::unlink(sp_p[s].c_str()); }\n"
             << "                    warp_report_io_error(\"warpdb: grace join sub-partition io error\");\n"
             << "                    break;\n"
             << "                }\n"
             << "                for (size_t s = 0; s < 16ULL; ++s) {\n"
             << "                    gstack.q.push_back({std::move(sb_p[s]), std::move(sp_p[s]), sb_c[s], sp_c[s], task.depth + 1, nsalt});\n"
             << "                }\n"
             << "                continue;\n"
             << "            }\n"
             << "            size_t cap = 64ULL; while (cap < static_cast<size_t>(bc) * 2ULL + 16ULL) cap <<= 1;\n"
             << "            size_t mask = cap - 1ULL;\n"
             << "            WarpVec<int32_t> buckets(cap, -1);\n"
             << "            WarpVec<GraceKey> b_keys; b_keys.reserve(static_cast<size_t>(bc));\n"
             << "            WarpVec<int32_t> b_rids; b_rids.reserve(static_cast<size_t>(bc));\n"
             << "            WarpVec<int32_t> b_next; b_next.reserve(static_cast<size_t>(bc));\n";
        if (varlen_k) out_ << "            GSArena _gp_b_arena;\n";
        out_ << "            if (bc > 0) {\n"
             << "                int bfd = ::open(task.bp.c_str(), O_RDONLY);\n"
             << "                if (bfd < 0) { cleanup_task(task); warp_report_io_error(\"warpdb: grace join build spill read open error\"); break; }\n";
        if (varlen_k) {
            out_ << "                WarpSpillReader brd(bfd, 32768ULL);\n"
                 << "                int64_t b_read = 0;\n"
                 << "                bool rok = true;\n"
                 << "                for (;;) {\n"
                 << "                    int hm = brd.has_more();\n"
                 << "                    if (hm <= 0) { if (hm < 0) rok = false; break; }\n"
                 << "                    GraceRec br{};\n"
                 << "                    if (!grace_read_rec(brd, br, &_gp_b_arena)) { rok = false; break; }\n"
                 << "                    int32_t idx = static_cast<int32_t>(b_keys.size());\n"
                 << "                    b_keys.push_back(br.key); b_rids.push_back(br.row_id);\n"
                 << "                    if (!br.is_null) {\n"
                 << "                        size_t sl = static_cast<size_t>(grace_hash_key(br.key, task.salt)) & mask;\n"
                 << "                        b_next.push_back(buckets[sl]); buckets[sl] = idx;\n"
                 << "                    } else { b_next.push_back(-1); }\n"
                 << "                    b_read++;\n"
                 << "                }\n"
                 << "                ::close(bfd);\n"
                 << "                if (!rok || b_read != bc) { cleanup_task(task); warp_report_io_error(\"warpdb: grace join build spill read error\"); break; }\n";
        } else {
            out_ << "                WarpVec<GraceRec> bbuf(static_cast<size_t>(bc));\n"
                 << "                size_t got = 0;\n"
                 << "                bool rok = warp_spill_read_some_checked(bfd, bbuf.data(), bbuf.size() * sizeof(GraceRec), got);\n"
                 << "                ::close(bfd);\n"
                 << "                if (!rok || got != bbuf.size() * sizeof(GraceRec)) { cleanup_task(task); warp_report_io_error(\"warpdb: grace join build spill read error\"); break; }\n"
                 << "                size_t bn = got / sizeof(GraceRec);\n"
                 << "                for (size_t k = 0; k < bn; ++k) {\n"
                 << "                    int32_t idx = static_cast<int32_t>(b_keys.size());\n"
                 << "                    b_keys.push_back(bbuf[k].key); b_rids.push_back(bbuf[k].row_id);\n"
                 << "                    if (!bbuf[k].is_null) {\n"
                 << "                        size_t sl = static_cast<size_t>(grace_hash_key(bbuf[k].key, task.salt)) & mask;\n"
                 << "                        b_next.push_back(buckets[sl]); buckets[sl] = idx;\n"
                 << "                    } else { b_next.push_back(-1); }\n"
                 << "                }\n";
        }
        out_ << "            }\n";
        if (emit_unmatched_b) {
            out_ << "            WarpVec<uint8_t> b_matched(b_rids.size(), 0);\n";
        }
        out_ << "            if (pc > 0) {\n"
             << "                int pfd = ::open(task.pp.c_str(), O_RDONLY);\n"
             << "                if (pfd < 0) { cleanup_task(task); warp_report_io_error(\"warpdb: grace join probe spill read open error\"); break; }\n"
             << "                int64_t total_pr = 0;\n"
             << "                auto handle_probe_rec = [&](const GraceRec& _prec) {\n"
             << "                    [[maybe_unused]] int64_t i = static_cast<int64_t>(_prec.row_id);\n"
             << "                    bool matched_any = false;\n"
             << "                    if (!_prec.is_null) {\n"
             << "                        uint64_t _ph = grace_hash_key(_prec.key, task.salt);\n"
             << "                        int32_t cur = buckets[static_cast<size_t>(_ph) & mask];\n"
             << "                        while (cur >= 0) {\n"
             << "                            if (b_keys[static_cast<size_t>(cur)] == _prec.key) {\n"
             << "                                [[maybe_unused]] int64_t r_1 = static_cast<int64_t>(b_rids[static_cast<size_t>(cur)]);\n";
        if (js.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
            for (const auto& s : pjs) out_ << "                                " << s << "\n";
            out_ << "                                if (!((" << pjok << ") && ((" << pjv << ") != 0))) { cur = b_next[static_cast<size_t>(cur)]; continue; }\n";
        }
        out_ << "                                matched_any = true;\n";
        if (emit_unmatched_b) out_ << "                                b_matched[static_cast<size_t>(cur)] = 1;\n";
        if (is_semi || is_anti) {
            out_ << "                                break;\n";
        } else {
            out_ << "                                do {\n";
            emit_join_level(1, body, "                                    ", false);
            out_ << "                                } while (0);\n";
        }
        out_ << "                            }\n"
             << "                            cur = b_next[static_cast<size_t>(cur)];\n"
             << "                        }\n"
             << "                    }\n";
        if (is_semi) {
            out_ << "                    if (matched_any) {\n"
                 << "                        [[maybe_unused]] int64_t r_1 = -1;\n"
                 << "                        do {\n";
            emit_join_level(1, body, "                            ", false);
            out_ << "                        } while (0);\n"
                 << "                    }\n";
        } else if (emit_unmatched_p) {
            out_ << "                    if (!matched_any) {\n"
                 << "                        [[maybe_unused]] int64_t r_1 = -1;\n"
                 << "                        do {\n";
            emit_join_level(1, body, "                            ", false);
            out_ << "                        } while (0);\n"
                 << "                    }\n";
        }
        out_ << "                };\n";
        if (varlen_k) {
            out_ << "                GSArena _gp_p_arena;\n"
                 << "                WarpSpillReader prd(pfd, 32768ULL);\n"
                 << "                for (;;) {\n"
                 << "                    if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
                 << "                    int hm = prd.has_more();\n"
                 << "                    if (hm <= 0) { if (hm < 0) warp_report_io_error(\"warpdb: grace join probe spill read error\"); break; }\n"
                 << "                    GraceRec _pr{};\n"
                 << "                    if (!grace_read_rec(prd, _pr, &_gp_p_arena)) { warp_report_io_error(\"warpdb: grace join probe spill read error\"); break; }\n"
                 << "                    total_pr++;\n"
                 << "                    handle_probe_rec(_pr);\n"
                 << "                    if ((total_pr & 1023LL) == 0LL) _gp_p_arena.reset();\n"
                 << "                }\n";
        } else {
            out_ << "                for (;;) {\n"
                 << "                    if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
                 << "                    size_t got = 0;\n"
                 << "                    if (!warp_spill_read_some_checked(pfd, pchunk.data(), pchunk.size() * sizeof(GraceRec), got) || (got % sizeof(GraceRec)) != 0) {\n"
                 << "                        warp_report_io_error(\"warpdb: grace join probe spill read error\");\n"
                 << "                        break;\n"
                 << "                    }\n"
                 << "                    size_t pn = got / sizeof(GraceRec);\n"
                 << "                    if (pn == 0) break;\n"
                 << "                    total_pr += static_cast<int64_t>(pn);\n"
                 << "                    for (size_t k = 0; k < pn; ++k) handle_probe_rec(pchunk[k]);\n"
                 << "                }\n";
        }
        out_ << "                ::close(pfd);\n"
             << "                if (!WARP_CANCELLED() && !warp_has_io_error() && total_pr != pc) {\n"
             << "                    cleanup_task(task);\n"
             << "                    warp_report_io_error(\"warpdb: grace join probe spill truncated read\");\n"
             << "                    break;\n"
             << "                }\n"
             << "            }\n";
        if (emit_unmatched_b) {
            out_ << "            if (!WARP_CANCELLED() && !warp_has_io_error()) {\n"
                 << "                [[maybe_unused]] int64_t i = -1;\n"
                 << "                for (size_t _bk = 0; _bk < b_rids.size(); ++_bk) {\n"
                 << "                    if (b_matched[_bk]) continue;\n"
                 << "                    [[maybe_unused]] int64_t r_1 = static_cast<int64_t>(b_rids[_bk]);\n";
            emit_join_level(1, body, "                    ", false);
            out_ << "                }\n"
                 << "            }\n";
        }
        out_ << "            cleanup_task(task);\n"
             << "        }\n";
        return;
    }
    if (p_.witness.enabled) {
        auto active_in = witness_active_inners();
        if (bind_rg_out_vec) out_ << "        auto& out_vec = rg_rows[tid];\n";
        out_ << "        for (const auto& _wr : witness_surv_t[tid]) {\n"
             << "            [[maybe_unused]] int64_t i = _wr.r0;\n";
        for (int32_t ij : active_in) {
            out_ << "            [[maybe_unused]] int64_t r_" << (ij + 1) << " = _wr.r_" << (ij + 1) << ";\n";
        }
        for (const auto& s : body) out_ << "            " << s << "\n";
        out_ << "        }\n";
        return;
    }
    if (is_inverted_semi()) {
        if (bind_rg_out_vec) out_ << "        auto& out_vec = rg_rows[tid];\n";
        out_ << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
             << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
             << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
             << "            int64_t i = semi_matched_rows[_si];\n";
        for (const auto& s : body) out_ << "            " << s << "\n";
        out_ << "        }\n";
        return;
    }
    if (has_late_build_inverted()) {
        size_t lj = p_.joins.size() - 1;
        const auto& ljs = p_.joins[lj];
        int32_t bslot = ljs.table_slot;
        std::string ktype = cpp_type_name(ljs.key_types[0]);
        auto pslots = late_payload_slots();
        if (bind_rg_out_vec) out_ << "        auto& out_vec = rg_rows[tid];\n";
        out_ << "        const auto* __restrict _lparts = lht.parts;\n"
             << "        int64_t _rlo = (t_rows[" << bslot << "] * tid) / nthreads;\n"
             << "        int64_t _rhi = (t_rows[" << bslot << "] * (tid + 1)) / nthreads;\n"
             << "        for (int64_t r_blk = _rlo; r_blk < _rhi; r_blk += 64) {\n"
             << "            int64_t r_end = (r_blk + 64 < _rhi) ? (r_blk + 64) : _rhi;\n"
             << "            int64_t _br[64]; " << ktype << " _bk[64]; uint64_t _bh[64]; int64_t _bn = 0;\n"
             << "            for (int64_t r_row = r_blk; r_row < r_end; ++r_row) {\n";
        emit_tomb_skip(bslot, "r_row", "                ");
        {
            std::vector<std::string> ks;
            auto [kv, _] = emit_expr(ljs.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, bslot, "r_row");
            for (const auto& s : ks) out_ << "                " << s << "\n";
            out_ << "                " << ktype << " _k = static_cast<" << ktype << ">(" << kv << ");\n"
                 << "                uint64_t _h = warp_mix_i64_raw(static_cast<uint64_t>(_k));\n"
                 << "                const auto& _pt = _lparts[_h >> 58];\n"
                 << "                WARP_PREFETCH(&_pt.bl_ptr[(_h >> 16) & _pt.bloom_mask]);\n"
                 << "                _br[_bn] = r_row; _bk[_bn] = _k; _bh[_bn] = _h; ++_bn;\n";
        }
        out_ << "            }\n"
             << "            int32_t _bm[64]; int64_t _bmn = 0;\n"
             << "            for (int64_t _q = 0; _q < _bn; ++_q) {\n"
             << "                const auto& _pt = _lparts[_bh[_q] >> 58];\n"
             << "                if (!_pt.bloom_may_contain(_bh[_q])) continue;\n"
             << "                WARP_PREFETCH(&_pt.b_ptr[_bh[_q] & _pt.mask]);\n"
             << "                _bm[_bmn++] = static_cast<int32_t>(_q);\n"
             << "            }\n"
             << "            for (int64_t _qi = 0; _qi < _bmn; ++_qi) {\n"
             << "                int64_t _q = _bm[_qi];\n"
             << "                const auto& _pt = _lparts[_bh[_q] >> 58];\n"
             << "                int32_t _head = _pt.find_head_no_bloom(_bk[_q], _bh[_q]);\n"
             << "                if (_head < 0) continue;\n"
             << "                [[maybe_unused]] int64_t r_" << bslot << " = _br[_q];\n";
        for (const auto& hs : outer_hoist) out_ << "                " << hs << "\n";
        out_ << "                for (int32_t _lc = _head; _lc >= 0; _lc = _pt.n_ptr[_lc]) {\n"
             << "                    const auto& _lt = _pt.t_ptr[_lc];\n";
        for (int32_t s : pslots) {
            if (s == 0) out_ << "                    [[maybe_unused]] int64_t i = _lt.r0;\n";
            else out_ << "                    [[maybe_unused]] int64_t r_" << s << " = _lt.r_" << s << ";\n";
        }
        if (ljs.post_filter) {
            std::vector<std::string> pjs;
            auto [pjv, pjok] = emit_expr(ljs.post_filter, pjs);
            for (const auto& s : pjs) out_ << "                    " << s << "\n";
            out_ << "                    if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
        }
        if (p_.post_join_filter) {
            std::vector<std::string> pj;
            auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
            for (const auto& s : pj) out_ << "                    " << s << "\n";
            out_ << "                    if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }
        for (const auto& s : body) out_ << "                    " << s << "\n";
        out_ << "                }\n"
             << "            }\n"
             << "        }\n";
        return;
    }
    const bool raw_next_rg = (emit_zero_hdr() && !needs_.needs_atomic);
    emit_hoist_join_views("        ");
    hoisted_jviews_ = true;
    out_ << "        for (;;) {\n";
    emit_morsel_bounds("            ", raw_next_rg);
    emit_probe_lz4_decode("            ");
    if (bind_rg_out_vec) out_ << "            auto& out_vec = rg_rows[pos];\n";
    for (const auto& s : morsel_init) out_ << "            " << s << "\n";
    if (can_use_prefetch_batch_probe()) {
        emit_prefetch_batch_rg_loop(body, "            ");
    } else if (try_emit_swar_rg_loop(body, "            ")) {
        // emitted
    } else {
        out_ << "            for (int64_t i = lo; i < hi; ++i) {\n";
        emit_probe_pipeline(body, "                ");
        out_ << "            }\n";
    }
    hoisted_jviews_ = false;
    for (const auto& s : morsel_flush) out_ << "            " << s << "\n";
    out_ << "        }\n";
}

void Codegen::emit_join_key_pack(
    const std::vector<ExprIRPtr>& key_exprs,
    const std::vector<WarpType>& key_types,
    const std::string& key_var,
    const std::string& ind,
    const std::string& row_var_0,
    int32_t build_override_slot,
    const std::string& build_override_idx,
    const std::string& null_action) {
    std::vector<std::string> ks, kgs;
    for (size_t ki = 0; ki < key_exprs.size(); ++ki) {
        auto [kv, kok] = emit_expr(key_exprs[ki], ks, row_var_0, "st", "gk", "wr", nullptr, false, build_override_slot, build_override_idx);
        if (kok != "true") kgs.push_back("(" + kok + ")");
        std::string cv = (key_types[ki] == WarpType::GERMAN_STRING || is_nested(key_types[ki]))
            ? kv
            : ("static_cast<" + std::string(cpp_type_name(key_types[ki])) + ">(" + kv + ")");
        ks.push_back(key_var + ".k" + std::to_string(ki) + " = " + cv + ";");
    }
    for (const auto& s : ks) out_ << ind << s << "\n";
    if (!kgs.empty()) {
        out_ << ind << "if (!(";
        for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
        out_ << ")) " << null_action << "\n";
    }
}

void Codegen::emit_unmatched_outer_joins(const std::vector<std::string>& leaf_body, const std::string& ind) {
    if (!has_full_or_right_join() || use_grace_spill_join()) return;
    bool prev_hj = hoisted_jviews_;
    hoisted_jviews_ = false;
    std::string ind1 = ind + "    ";
    std::string ind2 = ind + "        ";
    for (size_t j = 0; j < p_.joins.size(); ++j) {
        const auto& js = p_.joins[j];
        if (js.join_type != "FULL" && js.join_type != "RIGHT") continue;
        std::string jid = std::to_string(j);
        std::string rvar = "r_" + std::to_string(js.table_slot);
        out_ << ind << "{\n";
        emit_hoist_worker_ptrs(ind1, false);
        out_ << ind1 << "[[maybe_unused]] int64_t i = -1;\n";
        for (size_t k = 0; k < j; ++k) {
            out_ << ind1 << "[[maybe_unused]] int64_t r_" << p_.joins[k].table_slot << " = -1;\n";
        }
        out_ << ind1 << "for (int64_t " << rvar << " = 0; " << rvar << " < t_rows[" << js.table_slot << "]; ++" << rvar << ") {\n";
        emit_tomb_skip(js.table_slot, rvar, ind2);
        out_ << ind2 << "if (r_matched_" << jid << "[static_cast<size_t>(" << rvar << ")].load(WARP_MO_RELAXED)) continue;\n";
        emit_join_level(j + 1, leaf_body, ind2, false);
        out_ << ind1 << "}\n"
             << ind << "}\n";
    }
    hoisted_jviews_ = prev_hj;
}

}  // namespace warpdb::codegen_detail
