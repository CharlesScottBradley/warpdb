#include "warpdb/codegen_internal.hpp"

namespace warpdb::codegen_detail {

bool Codegen::can_use_fast_4way_global_agg() const {
    if (!p_.probe_table->tombstone_file.empty() || p_.has_unnest || uses_nested_ || p_.post_join_filter) return false;
    if (!p_.is_aggregate || !p_.group_keys.empty() || !p_.joins.empty() || p_.has_windows || p_.aggregates.empty()) return false;
    for (const auto& a : p_.aggregates) {
        if (a.filter != nullptr || a.distinct) return false;
        if (a.func != "COUNT_STAR" && a.func != "COUNT" && a.func != "SUM" && a.func != "AVG") return false;
        if (a.arg && (a.arg->nullable || is_gs_backed(a.arg->dtype) || a.arg->dtype == WarpType::UUID || a.arg->dtype == WarpType::INTERVAL || a.arg->dtype == WarpType::INET)) return false;
    }
    if (p_.probe_filter && p_.probe_filter->nullable) return false;
    if (!probe_stream_lz4_cols_.empty()) return false;
    if (p_.probe_filter && !is_branchless_safe(p_.probe_filter)) return false;
    for (const auto& a : p_.aggregates) if (a.arg && !is_branchless_safe(a.arg)) return false;
    // Late Materialization guard: if probe_filter is selective (>= 3 conjuncts, or an equality/IN/closed-range
    // SWAR-eligible predicate when aggregates read extra payload columns not in the filter), yield to
    // emit_general_global_agg() so SWAR-8/16/32 avoids unconditional DRAM loads on rejected rows.
    if (p_.probe_filter) {
        int iv_w = 0;
        auto count_and = [](auto&& self, const ExprIRPtr& e) -> int {
            if (!e) return 0;
            if (e->kind == ExprIR::Kind::Binary && e->op == "AND") return self(self, e->left) + self(self, e->right);
            return 1;
        };
        if (count_and(count_and, p_.probe_filter) >= 3) return false;
        if (!can_use_intvec_global_agg(iv_w)) {
            std::set<int32_t> filt_cols;
            for_each_expr(p_.probe_filter, [&](const ExprIRPtr& n) {
                if (n->kind == ExprIR::Kind::ColRef && n->table_slot == 0) filt_cols.insert(n->col_index);
            });
            bool reads_extra_payload = false;
            for (const auto& a : p_.aggregates) {
                if (!a.arg) continue;
                for_each_expr(a.arg, [&](const ExprIRPtr& n) {
                    if (n->kind == ExprIR::Kind::ColRef && n->table_slot == 0 && !filt_cols.contains(n->col_index)) {
                        reads_extra_payload = true;
                    }
                });
            }
            if (reads_extra_payload) {
                std::map<int32_t, uint8_t> bnd_mask; // bit 0: lower, bit 1: upper, bit 2: eq/in
                auto collect_sel = [&](auto&& self, const ExprIRPtr& e) -> void {
                    if (!e) return;
                    if (e->kind == ExprIR::Kind::Binary && e->op == "AND") {
                        self(self, e->left); self(self, e->right);
                        return;
                    }
                    auto is_swar_col = [&](const ExprIRPtr& ce) -> bool {
                        if (!ce || ce->kind != ExprIR::Kind::ColRef || ce->table_slot != 0 || ce->col_has_nulls) return false;
                        const ColumnMeta* cm = col_meta_for(0, ce->col_index);
                        if (!cm || col_is_nullable(cm)) return false;
                        if (cm->phys_encoding == PhysEncoding::FOR_U8 || cm->phys_encoding == PhysEncoding::FOR_U16 ||
                            cm->phys_encoding == PhysEncoding::FOR_U32 || cm->phys_encoding == PhysEncoding::DICT_U8 ||
                            cm->phys_encoding == PhysEncoding::SCALED_U8 || cm->phys_encoding == PhysEncoding::SCALED_I32) {
                            return true;
                        }
                        return cm->phys_encoding == PhysEncoding::RAW && (cm->dtype == WarpType::INT32 || cm->dtype == WarpType::DATE32);
                    };
                    if (e->kind == ExprIR::Kind::InList && !e->negated && e->args.size() <= 4 && is_swar_col(e->left)) {
                        bnd_mask[e->left->col_index] |= 4U;
                    } else if (e->kind == ExprIR::Kind::Binary && e->left && e->right) {
                        const ExprIRPtr* cp = nullptr;
                        std::string op = e->op;
                        auto is_bound_val = [](const ExprIRPtr& v) {
                            return (v->kind == ExprIR::Kind::Lit && !v->is_null) || v->kind == ExprIR::Kind::Param;
                        };
                        if (is_swar_col(e->left) && is_bound_val(e->right)) cp = &e->left;
                        else if (is_swar_col(e->right) && is_bound_val(e->left)) {
                            cp = &e->right;
                            if (op == "<") op = ">"; else if (op == "<=") op = ">=";
                            else if (op == ">") op = "<"; else if (op == ">=") op = "<=";
                        }
                        if (cp) {
                            if (op == "=") bnd_mask[(*cp)->col_index] |= 4U;
                            else if (op == ">" || op == ">=") bnd_mask[(*cp)->col_index] |= 1U;
                            else if (op == "<" || op == "<=") bnd_mask[(*cp)->col_index] |= 2U;
                        }
                    }
                };
                collect_sel(collect_sel, p_.probe_filter);
                for (const auto& kv : bnd_mask) {
                    if ((kv.second & 4U) != 0U || (kv.second & 3U) == 3U) return false;
                }
            }
        }
    }
    return true;
}

bool Codegen::can_use_intvec_global_agg(int& out_width_bits) const {
    if (p_.aggregates.size() != 1) return false;
    auto check_same_width_filter = [&](const ExprIRPtr& filt, int& width) -> bool {
        bool saw_col = false;
        auto walk = [&](auto&& self, const ExprIRPtr& e) -> bool {
            if (!e) return false;
            if (e->kind != ExprIR::Kind::Binary) return false;
            if (e->op == "AND" || e->op == "OR") {
                return self(self, e->left) && self(self, e->right);
            }
            if (e->op != "=" && e->op != "!=" && e->op != "<" && e->op != "<=" && e->op != ">" && e->op != ">=") {
                return false;
            }
            if (!e->left || !e->right) return false;
            auto check_operand = [&](const ExprIRPtr& opnd, const ExprIRPtr& other) -> bool {
                if (opnd->kind == ExprIR::Kind::ColRef) {
                    if (opnd->table_slot != 0) return false;
                    const ColumnMeta* cm = col_meta_for(0, opnd->col_index);
                    if (!cm || col_is_nullable(cm) || cm->phys_encoding == PhysEncoding::CONSTANT) return false;
                    if (is_gs_backed(cm->dtype) || cm->dtype == WarpType::UUID || cm->dtype == WarpType::INTERVAL || cm->dtype == WarpType::INET ||
                        is_float(cm->dtype) || cm->dtype == WarpType::DECIMAL128 || is_nested(cm->dtype)) {
                        return false;
                    }
                    int w = 0;
                    if (cm->phys_encoding == PhysEncoding::FOR_U32) {
                        if (other->kind != ExprIR::Kind::Lit || other->is_null || is_float(other->dtype) ||
                            other->dtype == WarpType::DECIMAL128 || is_string(other->dtype) || other->dtype == WarpType::BYTEA ||
                            other->dtype == WarpType::UUID || other->dtype == WarpType::INTERVAL || other->dtype == WarpType::INET) {
                            return false;
                        }
                        if (is_decimal(opnd->dtype) != is_decimal(other->dtype) ||
                            (is_decimal(opnd->dtype) && opnd->decimal_scale != other->decimal_scale)) {
                            return false;
                        }
                        w = 32;
                    } else if (cm->phys_encoding == PhysEncoding::RAW &&
                               (cm->dtype == WarpType::INT32 || cm->dtype == WarpType::DATE32)) {
                        if (other->kind == ExprIR::Kind::Lit) {
                            if (other->is_null || is_float(other->dtype) || other->dtype == WarpType::DECIMAL128 ||
                                is_string(other->dtype) || other->dtype == WarpType::BYTEA || other->dtype == WarpType::UUID ||
                                other->dtype == WarpType::INTERVAL || other->dtype == WarpType::INET ||
                                other->ival < INT32_MIN || other->ival > INT32_MAX) {
                                return false;
                            }
                        } else if (other->kind == ExprIR::Kind::Param) {
                            if (other->dtype != WarpType::INT32 && other->dtype != WarpType::DATE32) return false;
                        }
                        w = 32;
                    } else if (cm->phys_encoding == PhysEncoding::RAW &&
                               (cm->dtype == WarpType::INT64 || cm->dtype == WarpType::TIMESTAMP ||
                                cm->dtype == WarpType::TIMESTAMPTZ || cm->dtype == WarpType::DECIMAL64)) {
                        if (other->kind == ExprIR::Kind::Lit &&
                            (other->is_null || is_float(other->dtype) || other->dtype == WarpType::DECIMAL128 ||
                             is_string(other->dtype) || other->dtype == WarpType::BYTEA || other->dtype == WarpType::UUID ||
                             other->dtype == WarpType::INTERVAL || other->dtype == WarpType::INET)) {
                            return false;
                        }
                        w = 64;
                    } else {
                        return false;
                    }
                    if (width == 0) width = w;
                    else if (width != w) return false;
                    saw_col = true;
                    return true;
                }
                if (opnd->kind == ExprIR::Kind::Lit) {
                    return !opnd->is_null && !is_float(opnd->dtype) && opnd->dtype != WarpType::DECIMAL128 &&
                           !is_string(opnd->dtype) && opnd->dtype != WarpType::BYTEA && opnd->dtype != WarpType::UUID &&
                           opnd->dtype != WarpType::INTERVAL && opnd->dtype != WarpType::INET;
                }
                if (opnd->kind == ExprIR::Kind::Param) {
                    return !is_float(opnd->dtype) && opnd->dtype != WarpType::DECIMAL128 &&
                           !is_string(opnd->dtype) && opnd->dtype != WarpType::BYTEA && opnd->dtype != WarpType::UUID &&
                           opnd->dtype != WarpType::INTERVAL && opnd->dtype != WarpType::INET;
                }
                return false;
            };
            return check_operand(e->left, e->right) && check_operand(e->right, e->left);
        };
        return walk(walk, filt) && saw_col;
    };

    const auto& a = p_.aggregates[0];
    if ((a.func == "COUNT_STAR" || a.func == "COUNT") && p_.probe_filter != nullptr) {
        int fw = 0;
        if (check_same_width_filter(p_.probe_filter, fw) && (fw == 32 || fw == 64)) {
            out_width_bits = fw;
            return true;
        }
        return false;
    }
    if (a.func == "SUM" && !is_scaled_i128_agg(0) &&
        (a.dtype == WarpType::INT64 || a.dtype == WarpType::DECIMAL64) &&
        (agg_elides_has(0) || p_.probe_filter == nullptr) &&
        a.arg && a.arg->kind == ExprIR::Kind::ColRef && a.arg->table_slot == 0) {
        const ColumnMeta* acm = col_meta_for(0, a.arg->col_index);
        if (!acm || col_is_nullable(acm) || acm->phys_encoding != PhysEncoding::RAW) return false;
        if (acm->dtype != WarpType::INT64 && acm->dtype != WarpType::DECIMAL64) return false;
        if (p_.probe_filter != nullptr) {
            int fw = 0;
            if (!check_same_width_filter(p_.probe_filter, fw) || fw != 64) return false;
        }
        out_width_bits = 64;
        return true;
    }
    return false;
}

bool Codegen::agg_is_all_zero_init() const {
    for (const auto& gk : p_.group_keys) {
        if (is_nested(std::get<1>(gk)->dtype)) return false;
    }
    for (const auto& a : p_.aggregates) {
        if (a.distinct || a.func == "COUNT_DISTINCT" || a.func == "STRING_AGG" || a.func == "ARRAY_AGG" ||
            a.func == "JSONB_AGG" || a.func == "QUANTILE" || a.func == "CPP_UDAF" || is_nested(a.dtype) ||
            !a.order_by.empty()) {
            return false;
        }
    }
    return true;
}

void Codegen::collect_outer_hoists(
    int32_t outer_slot,
    std::vector<std::string>& stmts_out,
    std::unordered_map<std::string, std::pair<std::string, std::string>>& map_out) {
    auto only_uses_slot = [&](auto&& self, const ExprIRPtr& e, bool& saw) -> bool {
        if (!e) return true;
        if (e->kind == ExprIR::Kind::ColRef) {
            if (e->table_slot != outer_slot) return false;
            saw = true;
            return true;
        }
        if (!self(self, e->left, saw) || !self(self, e->right, saw)) return false;
        for (const auto& a : e->args) if (!self(self, a, saw)) return false;
        for (const auto& w : e->whens) if (!self(self, w.first, saw) || !self(self, w.second, saw)) return false;
        return true;
    };
    auto walk = [&](auto&& self, const ExprIRPtr& e) -> void {
        if (!e) return;
        if (e->kind == ExprIR::Kind::DateFunc && !e->nullable && e->dtype != WarpType::GERMAN_STRING) {
            bool saw = false;
            if (only_uses_slot(only_uses_slot, e, saw) && saw) {
                std::string ek = scaled_expr_key(e);
                if (!ek.empty() && !map_out.contains(ek)) {
                    std::vector<std::string> sub;
                    auto [ev, eok] = emit_expr(e, sub);
                    if (eok == "true") {
                        for (const auto& s : sub) stmts_out.push_back(s);
                        std::string hv = fresh("oh");
                        stmts_out.push_back("const " + std::string(cpp_type_name(e->dtype)) + " " + hv + " = static_cast<" + std::string(cpp_type_name(e->dtype)) + ">(" + ev + ");");
                        map_out[ek] = {hv, "true"};
                    }
                }
                return;
            }
        }
        self(self, e->left);
        self(self, e->right);
        for (const auto& a : e->args) self(self, a);
        for (const auto& w : e->whens) { self(self, w.first); self(self, w.second); }
    };
    for (const auto& gk : p_.group_keys) walk(walk, std::get<1>(gk));
    for (const auto& ag : p_.aggregates) {
        walk(walk, ag.arg);
        walk(walk, ag.filter);
    }
}

void Codegen::emit_agg_structs() {
    if (!p_.group_keys.empty()) {
        out_ << "struct GroupKey {\n";
        for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
            const auto& g = std::get<1>(p_.group_keys[ki]);
            out_ << "    " << cpp_type_name(g->dtype) << " k" << ki << "{};\n";
            if (g->nullable) out_ << "    uint8_t kv" << ki << " = 0;\n";
        }
        out_ << "    bool operator==(const GroupKey& o) const {\n        return ";
        for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
            if (ki > 0) out_ << " && ";
            const auto& g = std::get<1>(p_.group_keys[ki]);
            std::string eq = eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), g->dtype);
            if (g->nullable) out_ << "(kv" << ki << " == o.kv" << ki << " && (!kv" << ki << " || " << eq << "))";
            else out_ << eq;
        }
        out_ << ";\n    }\n};\n";
        if (p_.group_keys.size() == 1 && is_integer(std::get<1>(p_.group_keys[0])->dtype) && !std::get<1>(p_.group_keys[0])->nullable) {
            out_ << "static inline uint64_t hash_group_key(const GroupKey& g) {\n    return warp_mix_i64(static_cast<uint64_t>(g.k0));\n}\n\n";
        } else {
            out_ << "static inline uint64_t hash_group_key(const GroupKey& g) {\n    uint64_t h = 0x517cc1b727220a95ULL;\n";
            for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
                const auto& g = std::get<1>(p_.group_keys[ki]);
                if (g->nullable) {
                    out_ << "    if (g.kv" << ki << ") {\n";
                    emit_hash_field(out_, "g.k" + std::to_string(ki), g->dtype, std::to_string(ki));
                    out_ << "    } else { h = warp_mix64(h ^ 0x9e3779b9ULL); }\n";
                } else {
                    emit_hash_field(out_, "g.k" + std::to_string(ki), g->dtype, std::to_string(ki));
                }
            }
            out_ << "    return h ? h : 1ULL;\n}\n\n";
        }
    }

    bool has_fin = agg_needs_finalize();
    auto is_distinct_vec_agg = [](const AggSpec& a) -> bool {
        return a.distinct && a.arg &&
               (a.func == "SUM" || a.func == "AVG" || a.func == "COUNT" ||
                a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" ||
                a.func == "VAR_SAMP" || a.func == "VAR_POP");
    };

    out_ << "struct AggState {\n";
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if (is_distinct_vec_agg(a)) {
            out_ << "    WarpVec<" << cpp_type_name(a.arg->dtype) << "> a" << ai << "_dvals;\n";
        }
        if (a.func == "COUNT_STAR" || a.func == "COUNT") {
            if (agg_has_own_cnt(ai)) out_ << "    int64_t a" << ai << " = 0;\n";
        } else if (a.func == "SUM") {
            if (agg_has_own_sum(ai)) {
                bool fits64 = is_scaled_i128_agg(ai) && ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                std::string sum_ct = is_scaled_i128_agg(ai) ? (fits64 ? "int64_t" : "__int128") : cpp_type_name(a.dtype);
                out_ << "    " << sum_ct << " a" << ai << " = 0;\n";
                if (!agg_elides_has(ai)) out_ << "    int32_t a" << ai << "_has = 0;\n";
            }
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (is_scaled_i128_agg(ai)) {
                    bool fits64 = ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                    out_ << "    " << (fits64 ? "int64_t" : "__int128") << " a" << ai << "_isum = 0;\n";
                } else if (a.arg && is_decimal(a.arg->dtype)) {
                    out_ << "    __int128 a" << ai << "_isum = 0;\n";
                } else {
                    out_ << "    double a" << ai << "_sum = 0.0;\n";
                }
            }
            if (agg_has_own_cnt(ai)) {
                out_ << "    int64_t a" << ai << "_cnt = 0;\n";
            }
        } else if (a.func == "MIN") {
            out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << "{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "MAX") {
            out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << "{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "COUNT_DISTINCT") {
            std::string cd_ct = cpp_type_name(a.arg->dtype);
            if (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) {
                out_ << "    WarpVec<" << cd_ct << "> a" << ai << "_vals;\n    int64_t a" << ai << " = 0;\n";
            } else {
                std::string eq_inl = eq_expr("a" + std::to_string(ai) + "_inl[_k]", "v", a.arg->dtype);
                out_ << "    " << cd_ct << " a" << ai << "_inl[8]{};\n"
                     << "    uint32_t a" << ai << "_in = 0;\n"
                     << "    WarpVec<" << cd_ct << "> a" << ai << "_vals;\n"
                     << "    int64_t a" << ai << " = 0;\n"
                     << "    inline void a" << ai << "_add(" << cd_ct << " v) {\n"
                     << "        if (a" << ai << "_vals.empty()) [[likely]] {\n"
                     << "            for (uint32_t _k = 0; _k < a" << ai << "_in; ++_k) if (" << eq_inl << ") return;\n"
                     << "            if (a" << ai << "_in < 8U) [[likely]] { a" << ai << "_inl[a" << ai << "_in++] = v; return; }\n"
                     << "            a" << ai << "_vals.reserve(16);\n"
                     << "            for (uint32_t _k = 0; _k < 8U; ++_k) a" << ai << "_vals.push_back(a" << ai << "_inl[_k]);\n"
                     << "        }\n"
                     << "        a" << ai << "_vals.push_back(v);\n"
                     << "    }\n";
            }
        } else if (a.func == "STRING_AGG") {
            if (!a.order_by.empty()) {
                out_ << "    struct OrdItem_" << ai << " {\n        GSView val{};\n";
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    WarpType odt = a.order_by[ok_i].expr->dtype;
                    out_ << "        " << (odt == WarpType::DICT_STRING ? "GSView" : cpp_type_name(odt)) << " k" << ok_i << "{};\n";
                    if (a.order_by[ok_i].expr->nullable) out_ << "        uint8_t kv" << ok_i << " = 0;\n";
                }
                out_ << "    };\n    WarpVec<OrdItem_" << ai << "> a" << ai << "_oitems;\n";
            } else {
                out_ << "    WarpVec<GSView> a" << ai << "_parts;\n";
            }
            out_ << "    GSView a" << ai << "_sep{};\n    GSView a" << ai << "{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
            if (!a.order_by.empty()) {
                out_ << "    struct OrdItem_" << ai << " {\n        WarpNested val{};\n";
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    WarpType odt = a.order_by[ok_i].expr->dtype;
                    out_ << "        " << (odt == WarpType::DICT_STRING ? "GSView" : cpp_type_name(odt)) << " k" << ok_i << "{};\n";
                    if (a.order_by[ok_i].expr->nullable) out_ << "        uint8_t kv" << ok_i << " = 0;\n";
                }
                out_ << "    };\n    WarpVec<OrdItem_" << ai << "> a" << ai << "_oitems;\n";
            } else {
                out_ << "    WarpVec<WarpNested> a" << ai << "_items;\n";
            }
            out_ << "    " << (a.func == "JSONB_AGG" ? "GSView" : "WarpNested") << " a" << ai << "{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" || a.func == "VAR_SAMP" || a.func == "VAR_POP") {
            out_ << "    int64_t a" << ai << "_cnt = 0;\n    double a" << ai << "_mean = 0.0;\n    double a" << ai << "_m2 = 0.0;\n";
        } else if (a.func == "QUANTILE") {
            out_ << "    WarpVec<double> a" << ai << "_vals;\n    double a" << ai << " = 0.0;\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
            out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << "{};\n    " << cpp_type_name(a.arg2->dtype) << " a" << ai << "_ord{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "FIRST" || a.func == "LAST") {
            out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << "{};\n    int32_t a" << ai << "_has = 0;\n";
        } else if (a.func == "CPP_UDAF") {
            out_ << "    " << a.udaf->cpp_fn_name << "::State a" << ai << "_udaf{};\n    int32_t a" << ai << "_has = 0;\n";
        }
    }
    if (!p_.fd_tracked_slots.empty()) {
        for (int32_t fds : p_.fd_tracked_slots) {
            out_ << "    int32_t fd_r_" << fds << " = 0;\n";
        }
        out_ << "    int32_t fd_has = 0;\n";
    }
    out_ << "    void merge(const AggState& o) {\n";
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        std::string id = std::to_string(ai);
        if (is_distinct_vec_agg(a)) {
            out_ << "        a" << id << "_dvals.insert(a" << id << "_dvals.end(), o.a" << id << "_dvals.begin(), o.a" << id << "_dvals.end());\n";
            continue;
        }
        if (a.func == "COUNT_STAR" || a.func == "COUNT") {
            if (agg_has_own_cnt(ai)) out_ << "        a" << id << " += o.a" << id << ";\n";
        } else if (a.func == "SUM") {
            if (agg_has_own_sum(ai)) {
                if (a.dtype == WarpType::DECIMAL128 && (!is_scaled_i128_agg(ai) || !(ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0))) {
                    if (agg_elides_has(ai)) out_ << "        warp_checked_add_dec128(a" << id << ", o.a" << id << ");\n";
                    else out_ << "        if (o.a" << id << "_has) { warp_checked_add_dec128(a" << id << ", o.a" << id << "); a" << id << "_has = 1; }\n";
                } else {
                    if (agg_elides_has(ai)) out_ << "        a" << id << " += o.a" << id << ";\n";
                    else out_ << "        if (o.a" << id << "_has) { a" << id << " += o.a" << id << "; a" << id << "_has = 1; }\n";
                }
            }
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (is_scaled_i128_agg(ai) || (a.arg && is_decimal(a.arg->dtype))) {
                    out_ << "        a" << id << "_isum += o.a" << id << "_isum;\n";
                } else {
                    out_ << "        a" << id << "_sum += o.a" << id << "_sum;\n";
                }
            }
            if (agg_has_own_cnt(ai)) {
                out_ << "        a" << id << "_cnt += o.a" << id << "_cnt;\n";
            }
        } else if (a.func == "MIN") {
            out_ << "        if (o.a" << id << "_has) { if (!a" << id << "_has || " << lt_expr("o.a" + id, "a" + id, a.dtype) << ") a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
        } else if (a.func == "MAX") {
            out_ << "        if (o.a" << id << "_has) { if (!a" << id << "_has || " << gt_expr("o.a" + id, "a" + id, a.dtype) << ") a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
        } else if (a.func == "COUNT_DISTINCT") {
            if (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) {
                out_ << "        a" << id << "_vals.insert(a" << id << "_vals.end(), o.a" << id << "_vals.begin(), o.a" << id << "_vals.end());\n";
            } else {
                out_ << "        if (o.a" << id << "_vals.empty()) {\n"
                     << "            for (uint32_t _k = 0; _k < o.a" << id << "_in; ++_k) a" << id << "_add(o.a" << id << "_inl[_k]);\n"
                     << "        } else {\n"
                     << "            if (a" << id << "_vals.empty()) {\n"
                     << "                a" << id << "_vals.reserve(static_cast<size_t>(a" << id << "_in) + o.a" << id << "_vals.size());\n"
                     << "                for (uint32_t _k = 0; _k < a" << id << "_in; ++_k) a" << id << "_vals.push_back(a" << id << "_inl[_k]);\n"
                     << "            }\n"
                     << "            a" << id << "_vals.insert(a" << id << "_vals.end(), o.a" << id << "_vals.begin(), o.a" << id << "_vals.end());\n"
                     << "        }\n";
            }
        } else if (a.func == "STRING_AGG") {
            if (!a.order_by.empty()) {
                out_ << "        if (!o.a" << id << "_oitems.empty()) { a" << id << "_oitems.insert(a" << id << "_oitems.end(), o.a" << id << "_oitems.begin(), o.a" << id << "_oitems.end()); if (!a" << id << "_has) a" << id << "_sep = o.a" << id << "_sep; a" << id << "_has = 1; }\n";
            } else {
                out_ << "        if (!o.a" << id << "_parts.empty()) { a" << id << "_parts.insert(a" << id << "_parts.end(), o.a" << id << "_parts.begin(), o.a" << id << "_parts.end()); if (!a" << id << "_has) a" << id << "_sep = o.a" << id << "_sep; a" << id << "_has = 1; }\n";
            }
        } else if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
            if (!a.order_by.empty()) {
                out_ << "        if (o.a" << id << "_has) { a" << id << "_oitems.insert(a" << id << "_oitems.end(), o.a" << id << "_oitems.begin(), o.a" << id << "_oitems.end()); a" << id << "_has = 1; }\n";
            } else {
                out_ << "        if (o.a" << id << "_has) { a" << id << "_items.insert(a" << id << "_items.end(), o.a" << id << "_items.begin(), o.a" << id << "_items.end()); a" << id << "_has = 1; }\n";
            }
        } else if (a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" || a.func == "VAR_SAMP" || a.func == "VAR_POP") {
            out_ << "        if (o.a" << id << "_cnt > 0) {\n"
                 << "            if (a" << id << "_cnt == 0) { a" << id << "_cnt = o.a" << id << "_cnt; a" << id << "_mean = o.a" << id << "_mean; a" << id << "_m2 = o.a" << id << "_m2; }\n"
                 << "            else { int64_t nc = a" << id << "_cnt + o.a" << id << "_cnt; double d = o.a" << id << "_mean - a" << id << "_mean; a" << id << "_mean += d * (double(o.a" << id << "_cnt) / double(nc)); a" << id << "_m2 += o.a" << id << "_m2 + d * d * (double(a" << id << "_cnt) * double(o.a" << id << "_cnt) / double(nc)); a" << id << "_cnt = nc; }\n"
                 << "        }\n";
        } else if (a.func == "QUANTILE") {
            out_ << "        a" << id << "_vals.insert(a" << id << "_vals.end(), o.a" << id << "_vals.begin(), o.a" << id << "_vals.end());\n";
        } else if (a.func == "ARG_MAX") {
            out_ << "        if (o.a" << id << "_has && (!a" << id << "_has || " << gt_expr("o.a" + id + "_ord", "a" + id + "_ord", a.arg2->dtype) << ")) { a" << id << " = o.a" << id << "; a" << id << "_ord = o.a" << id << "_ord; a" << id << "_has = 1; }\n";
        } else if (a.func == "ARG_MIN") {
            out_ << "        if (o.a" << id << "_has && (!a" << id << "_has || " << lt_expr("o.a" + id + "_ord", "a" + id + "_ord", a.arg2->dtype) << ")) { a" << id << " = o.a" << id << "; a" << id << "_ord = o.a" << id << "_ord; a" << id << "_has = 1; }\n";
        } else if (a.func == "FIRST") {
            out_ << "        if (!a" << id << "_has && o.a" << id << "_has) { a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
        } else if (a.func == "LAST") {
            out_ << "        if (o.a" << id << "_has) { a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
        } else if (a.func == "CPP_UDAF") {
            out_ << "        if (o.a" << id << "_has) { if (!a" << id << "_has) { a" << id << "_udaf = o.a" << id << "_udaf; a" << id << "_has = 1; } else { "
                 << a.udaf->cpp_fn_name << "::merge(a" << id << "_udaf, o.a" << id << "_udaf); } }\n";
        }
    }
    if (!p_.fd_tracked_slots.empty()) {
        out_ << "        if (!fd_has && o.fd_has) { fd_has = 1;";
        for (int32_t fds : p_.fd_tracked_slots) {
            out_ << " fd_r_" << fds << " = o.fd_r_" << fds << ";";
        }
        out_ << " }\n";
    }
    out_ << "    }\n";
    if (has_fin) {
        out_ << "    void finalize() {\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (is_distinct_vec_agg(a)) {
                WarpType adt = a.arg->dtype;
                std::string act = cpp_type_name(adt);
                out_ << "        {\n"
                     << "            auto& dv = a" << ai << "_dvals;\n";
                if (is_gs_backed(adt)) {
                    out_ << "            warp_sort(dv.begin(), dv.end(), [](const GSView& x, const GSView& y){ return gs_cmp(x, y) < 0; });\n"
                         << "            auto dend = warp_unique(dv.begin(), dv.end(), [](const GSView& x, const GSView& y){ return gs_eq(x, y); });\n";
                } else if (is_nested(adt)) {
                    out_ << "            warp_sort(dv.begin(), dv.end(), [](const WarpNested& x, const WarpNested& y){ return wn_lt(x, y); });\n"
                         << "            auto dend = warp_unique(dv.begin(), dv.end(), [](const WarpNested& x, const WarpNested& y){ return wn_eq(x, y); });\n";
                } else if (adt == WarpType::FLOAT64) {
                    out_ << "            warp_sort(dv.begin(), dv.end(), [](double x, double y){ return warp_f64_lt(x, y); });\n"
                         << "            auto dend = warp_unique(dv.begin(), dv.end(), [](double x, double y){ return warp_f64_eq(x, y); });\n";
                } else if (adt == WarpType::FLOAT32) {
                    out_ << "            warp_sort(dv.begin(), dv.end(), [](float x, float y){ return warp_f32_lt(x, y); });\n"
                         << "            auto dend = warp_unique(dv.begin(), dv.end(), [](float x, float y){ return warp_f32_eq(x, y); });\n";
                } else {
                    out_ << "            warp_sort(dv.begin(), dv.end());\n"
                         << "            auto dend = warp_unique(dv.begin(), dv.end());\n";
                }
                if (a.func == "COUNT") {
                    out_ << "            a" << ai << " = static_cast<int64_t>(dend - dv.begin());\n";
                } else if (a.func == "SUM") {
                    if (a.dtype == WarpType::DECIMAL128) {
                        out_ << "            a" << ai << " = 0; a" << ai << "_has = 0;\n"
                             << "            for (auto it = dv.begin(); it != dend; ++it) { warp_checked_add_dec128(a" << ai << ", static_cast<__int128>(*it)); a" << ai << "_has = 1; }\n";
                    } else {
                        out_ << "            a" << ai << " = 0; a" << ai << "_has = 0;\n"
                             << "            for (auto it = dv.begin(); it != dend; ++it) { a" << ai << " += static_cast<" << cpp_type_name(a.dtype) << ">(*it); a" << ai << "_has = 1; }\n";
                    }
                } else if (a.func == "AVG") {
                    if (is_decimal(adt)) {
                        out_ << "            a" << ai << "_isum = 0; a" << ai << "_cnt = 0;\n"
                             << "            for (auto it = dv.begin(); it != dend; ++it) { a" << ai << "_isum += static_cast<__int128>(*it); a" << ai << "_cnt += 1; }\n";
                    } else {
                        out_ << "            a" << ai << "_sum = 0.0; a" << ai << "_cnt = 0;\n"
                             << "            for (auto it = dv.begin(); it != dend; ++it) { a" << ai << "_sum += static_cast<double>(*it); a" << ai << "_cnt += 1; }\n";
                    }
                } else {
                    std::string dex = is_decimal(adt)
                        ? ("(static_cast<double>(*it) / " + cpp_double_lit(std::pow(10.0, a.arg->decimal_scale)) + ")")
                        : "static_cast<double>(*it)";
                    out_ << "            a" << ai << "_cnt = 0; a" << ai << "_mean = 0.0; a" << ai << "_m2 = 0.0;\n"
                         << "            for (auto it = dv.begin(); it != dend; ++it) {\n"
                         << "                double _dx = " << dex << "; a" << ai << "_cnt += 1;\n"
                         << "                double _d1 = _dx - a" << ai << "_mean; a" << ai << "_mean += _d1 / double(a" << ai << "_cnt);\n"
                         << "                double _d2 = _dx - a" << ai << "_mean; a" << ai << "_m2 += _d1 * _d2;\n"
                         << "            }\n";
                }
                (void)act;
                out_ << "        }\n";
            } else if (a.func == "COUNT_DISTINCT") {
                if (is_gs_backed(a.arg->dtype)) {
                    out_ << "        auto& v" << ai << " = a" << ai << "_vals;\n";
                    out_ << "        warp_sort(v" << ai << ".begin(), v" << ai << ".end(), [](const GSView& x, const GSView& y){ return gs_cmp(x,y) < 0; });\n";
                    out_ << "        a" << ai << " = static_cast<int64_t>(warp_unique(v" << ai << ".begin(), v" << ai << ".end(), [](const GSView& x, const GSView& y){ return gs_eq(x,y); }) - v" << ai << ".begin());\n";
                } else if (is_nested(a.arg->dtype)) {
                    out_ << "        auto& v" << ai << " = a" << ai << "_vals;\n";
                    out_ << "        warp_sort(v" << ai << ".begin(), v" << ai << ".end(), [](const WarpNested& x, const WarpNested& y){ return wn_lt(x,y); });\n";
                    out_ << "        a" << ai << " = static_cast<int64_t>(warp_unique(v" << ai << ".begin(), v" << ai << ".end(), [](const WarpNested& x, const WarpNested& y){ return wn_eq(x,y); }) - v" << ai << ".begin());\n";
                } else if (is_float(a.arg->dtype)) {
                    std::string cd_ct = cpp_type_name(a.arg->dtype);
                    std::string flt = (a.arg->dtype == WarpType::FLOAT32) ? "warp_f32_lt" : "warp_f64_lt";
                    std::string feq = (a.arg->dtype == WarpType::FLOAT32) ? "warp_f32_eq" : "warp_f64_eq";
                    out_ << "        if (a" << ai << "_vals.empty()) {\n"
                         << "            a" << ai << " = static_cast<int64_t>(a" << ai << "_in);\n"
                         << "        } else {\n"
                         << "            auto& v" << ai << " = a" << ai << "_vals;\n"
                         << "            warp_sort(v" << ai << ".begin(), v" << ai << ".end(), [](" << cd_ct << " x, " << cd_ct << " y){ return " << flt << "(x, y); });\n"
                         << "            a" << ai << " = static_cast<int64_t>(warp_unique(v" << ai << ".begin(), v" << ai << ".end(), [](" << cd_ct << " x, " << cd_ct << " y){ return " << feq << "(x, y); }) - v" << ai << ".begin());\n"
                         << "        }\n";
                } else {
                    out_ << "        if (a" << ai << "_vals.empty()) {\n"
                         << "            a" << ai << " = static_cast<int64_t>(a" << ai << "_in);\n"
                         << "        } else {\n"
                         << "            auto& v" << ai << " = a" << ai << "_vals;\n"
                         << "            warp_sort(v" << ai << ".begin(), v" << ai << ".end());\n"
                         << "            a" << ai << " = static_cast<int64_t>(warp_unique(v" << ai << ".begin(), v" << ai << ".end()) - v" << ai << ".begin());\n"
                         << "        }\n";
                }
            } else if (a.func == "STRING_AGG") {
                if (!a.order_by.empty()) {
                    out_ << "        if (!a" << ai << "_oitems.empty()) {\n"
                         << "            warp_sort(a" << ai << "_oitems.begin(), a" << ai << "_oitems.end(), [](const OrdItem_" << ai << "& _x, const OrdItem_" << ai << "& _y) {\n";
                    for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                        const auto& ob = a.order_by[ok_i];
                        std::string kf = "k" + std::to_string(ok_i);
                        std::string kvf = "kv" + std::to_string(ok_i);
                        WarpType dt = ob.expr->dtype;
                        if (ob.expr->nullable) {
                            out_ << "                if (_x." << kvf << " != _y." << kvf << ") return " << (ob.nulls_first ? ("_x." + kvf + " == 0") : ("_x." + kvf + " != 0")) << ";\n"
                                 << "                if (_x." << kvf << ") {\n";
                        }
                        if (is_gs_backed(dt) || dt == WarpType::DICT_STRING) {
                            out_ << "                int _c = gs_cmp(_x." << kf << ", _y." << kf << "); if (_c != 0) return _c " << (ob.desc ? "> 0" : "< 0") << ";\n";
                        } else if (is_nested(dt)) {
                            out_ << "                if (!wn_eq(_x." << kf << ", _y." << kf << ")) return " << (ob.desc ? ("wn_lt(_y." + kf + ", _x." + kf + ")") : ("wn_lt(_x." + kf + ", _y." + kf + ")")) << ";\n";
                        } else if (is_float(dt)) {
                            std::string feq = (dt == WarpType::FLOAT32) ? "warp_f32_eq" : "warp_f64_eq";
                            std::string flt = (dt == WarpType::FLOAT32) ? "warp_f32_lt" : "warp_f64_lt";
                            out_ << "                if (!" << feq << "(_x." << kf << ", _y." << kf << ")) return "
                                 << (ob.desc ? (flt + "(_y." + kf + ", _x." + kf + ")") : (flt + "(_x." + kf + ", _y." + kf + ")")) << ";\n";
                        } else {
                            out_ << "                if (!(" << eq_expr("_x." + kf, "_y." + kf, dt) << ")) return "
                                 << (ob.desc ? gt_expr("_x." + kf, "_y." + kf, dt) : lt_expr("_x." + kf, "_y." + kf, dt)) << ";\n";
                        }
                        if (ob.expr->nullable) out_ << "                }\n";
                    }
                    out_ << "                return false;\n            });\n";
                    if (a.distinct) {
                        out_ << "            { WarpVec<OrdItem_" << ai << "> _ded; _ded.reserve(a" << ai << "_oitems.size());\n"
                             << "              size_t _dc = 16; while (_dc < a" << ai << "_oitems.size() * 2 + 8) _dc <<= 1;\n"
                             << "              WarpVec<uint64_t> _dh(_dc, 0); WarpVec<size_t> _di(_dc, 0); size_t _dm = _dc - 1;\n"
                             << "              for (auto& _it : a" << ai << "_oitems) {\n"
                             << "                  uint64_t _h = gs_hash(_it.val); if (!_h) _h = 1; size_t _sl = _h & _dm; bool _f = false;\n"
                             << "                  while (_dh[_sl]) { if (_dh[_sl] == _h && gs_eq(_ded[_di[_sl]].val, _it.val)) { _f = true; break; } _sl = (_sl + 1) & _dm; }\n"
                             << "                  if (!_f) { _dh[_sl] = _h; _di[_sl] = _ded.size(); _ded.push_back(warp_move(_it)); }\n"
                             << "              }\n"
                             << "              a" << ai << "_oitems.swap(_ded); }\n";
                    }
                    out_ << "            size_t tot = (a" << ai << "_oitems.size() - 1) * a" << ai << "_sep.len;\n"
                         << "            for (const auto& pt : a" << ai << "_oitems) tot += pt.val.len;\n"
                         << "            WarpVec<char> buf; buf.reserve(tot);\n"
                         << "            char tsep[12]; const char* sp = gs_bytes(a" << ai << "_sep, tsep);\n"
                         << "            for (size_t k = 0; k < a" << ai << "_oitems.size(); ++k) {\n"
                         << "                if (k > 0 && a" << ai << "_sep.len > 0) buf.insert(buf.end(), sp, sp + a" << ai << "_sep.len);\n"
                         << "                char tp[12]; const char* pp = gs_bytes(a" << ai << "_oitems[k].val, tp);\n"
                         << "                buf.insert(buf.end(), pp, pp + a" << ai << "_oitems[k].val.len);\n"
                         << "            }\n"
                         << "            a" << ai << " = gs_make_owned(buf.data(), static_cast<uint32_t>(buf.size()));\n"
                         << "            a" << ai << "_has = 1;\n"
                         << "        }\n";
                } else {
                    out_ << "        if (!a" << ai << "_parts.empty()) {\n";
                    if (a.distinct) {
                        out_ << "            warp_sort(a" << ai << "_parts.begin(), a" << ai << "_parts.end(), [](const GSView& x, const GSView& y){ return gs_cmp(x, y) < 0; });\n"
                             << "            a" << ai << "_parts.erase(warp_unique(a" << ai << "_parts.begin(), a" << ai << "_parts.end(), [](const GSView& x, const GSView& y){ return gs_eq(x, y); }), a" << ai << "_parts.end());\n";
                    }
                    out_ << "            size_t tot = (a" << ai << "_parts.size() - 1) * a" << ai << "_sep.len;\n"
                         << "            for (const auto& pt : a" << ai << "_parts) tot += pt.len;\n"
                         << "            WarpVec<char> buf; buf.reserve(tot);\n"
                         << "            char tsep[12]; const char* sp = gs_bytes(a" << ai << "_sep, tsep);\n"
                         << "            for (size_t k = 0; k < a" << ai << "_parts.size(); ++k) {\n"
                         << "                if (k > 0 && a" << ai << "_sep.len > 0) buf.insert(buf.end(), sp, sp + a" << ai << "_sep.len);\n"
                         << "                char tp[12]; const char* pp = gs_bytes(a" << ai << "_parts[k], tp);\n"
                         << "                buf.insert(buf.end(), pp, pp + a" << ai << "_parts[k].len);\n"
                         << "            }\n"
                         << "            a" << ai << " = gs_make_owned(buf.data(), static_cast<uint32_t>(buf.size()));\n"
                         << "            a" << ai << "_has = 1;\n"
                         << "        }\n";
                }
            } else if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
                out_ << "        if (a" << ai << "_has) {\n";
                if (!a.order_by.empty()) {
                    out_ << "            warp_sort(a" << ai << "_oitems.begin(), a" << ai << "_oitems.end(), [](const OrdItem_" << ai << "& _x, const OrdItem_" << ai << "& _y) {\n";
                    for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                        const auto& ob = a.order_by[ok_i];
                        std::string kf = "k" + std::to_string(ok_i);
                        std::string kvf = "kv" + std::to_string(ok_i);
                        WarpType dt = ob.expr->dtype;
                        if (ob.expr->nullable) {
                            out_ << "                if (_x." << kvf << " != _y." << kvf << ") return " << (ob.nulls_first ? ("_x." + kvf + " == 0") : ("_x." + kvf + " != 0")) << ";\n"
                                 << "                if (_x." << kvf << ") {\n";
                        }
                        if (is_gs_backed(dt) || dt == WarpType::DICT_STRING) {
                            out_ << "                int _c = gs_cmp(_x." << kf << ", _y." << kf << "); if (_c != 0) return _c " << (ob.desc ? "> 0" : "< 0") << ";\n";
                        } else if (is_nested(dt)) {
                            out_ << "                if (!wn_eq(_x." << kf << ", _y." << kf << ")) return " << (ob.desc ? ("wn_lt(_y." + kf + ", _x." + kf + ")") : ("wn_lt(_x." + kf + ", _y." + kf + ")")) << ";\n";
                        } else if (is_float(dt)) {
                            std::string feq = (dt == WarpType::FLOAT32) ? "warp_f32_eq" : "warp_f64_eq";
                            std::string flt = (dt == WarpType::FLOAT32) ? "warp_f32_lt" : "warp_f64_lt";
                            out_ << "                if (!" << feq << "(_x." << kf << ", _y." << kf << ")) return "
                                 << (ob.desc ? (flt + "(_y." + kf + ", _x." + kf + ")") : (flt + "(_x." + kf + ", _y." + kf + ")")) << ";\n";
                        } else {
                            out_ << "                if (!(" << eq_expr("_x." + kf, "_y." + kf, dt) << ")) return "
                                 << (ob.desc ? gt_expr("_x." + kf, "_y." + kf, dt) : lt_expr("_x." + kf, "_y." + kf, dt)) << ";\n";
                        }
                        if (ob.expr->nullable) out_ << "                }\n";
                    }
                    out_ << "                return false;\n            });\n";
                    if (a.distinct) {
                        out_ << "            { WarpVec<OrdItem_" << ai << "> _ded; _ded.reserve(a" << ai << "_oitems.size());\n"
                             << "              size_t _dc = 16; while (_dc < a" << ai << "_oitems.size() * 2 + 8) _dc <<= 1;\n"
                             << "              WarpVec<uint64_t> _dh(_dc, 0); WarpVec<size_t> _di(_dc, 0); size_t _dm = _dc - 1;\n"
                             << "              for (auto& _it : a" << ai << "_oitems) {\n"
                             << "                  uint64_t _h = wn_hash(_it.val); if (!_h) _h = 1; size_t _sl = _h & _dm; bool _f = false;\n"
                             << "                  while (_dh[_sl]) { if (_dh[_sl] == _h && wn_eq(_ded[_di[_sl]].val, _it.val)) { _f = true; break; } _sl = (_sl + 1) & _dm; }\n"
                             << "                  if (!_f) { _dh[_sl] = _h; _di[_sl] = _ded.size(); _ded.push_back(warp_move(_it)); }\n"
                             << "              }\n"
                             << "              a" << ai << "_oitems.swap(_ded); }\n";
                    }
                    out_ << "            WarpNested _arr{}; _arr.tag = 5; _arr.elems.reserve(a" << ai << "_oitems.size());\n"
                         << "            for (const auto& _oi : a" << ai << "_oitems) _arr.elems.push_back(_oi.val);\n";
                    if (a.func == "JSONB_AGG") {
                        out_ << "            a" << ai << " = wn_to_json_gs(_arr);\n";
                    } else {
                        out_ << "            a" << ai << " = warp_move(_arr);\n";
                    }
                } else {
                    if (a.distinct) {
                        out_ << "            warp_sort(a" << ai << "_items.begin(), a" << ai << "_items.end(), [](const WarpNested& x, const WarpNested& y){ return wn_lt(x, y); });\n"
                             << "            a" << ai << "_items.erase(warp_unique(a" << ai << "_items.begin(), a" << ai << "_items.end(), [](const WarpNested& x, const WarpNested& y){ return wn_eq(x, y); }), a" << ai << "_items.end());\n";
                    }
                    if (a.func == "JSONB_AGG") {
                        out_ << "            WarpNested _arr{}; _arr.tag = 5; _arr.elems = a" << ai << "_items;\n"
                             << "            a" << ai << " = wn_to_json_gs(_arr);\n";
                    } else {
                        out_ << "            a" << ai << ".tag = 5; a" << ai << ".elems = a" << ai << "_items;\n";
                    }
                }
                out_ << "        }\n";
            } else if (a.func == "QUANTILE") {
                out_ << "        auto& qv" << ai << " = a" << ai << "_vals;\n"
                     << "        if (!qv" << ai << ".empty()) {\n"
                     << "            warp_sort(qv" << ai << ".begin(), qv" << ai << ".end(), [](double x, double y){ return "
                     << (a.quantile_desc ? "warp_f64_lt(y, x)" : "warp_f64_lt(x, y)") << "; });\n";
                if (a.distinct) {
                    out_ << "            qv" << ai << ".erase(warp_unique(qv" << ai << ".begin(), qv" << ai << ".end(), [](double x, double y){ return warp_f64_eq(x, y); }), qv" << ai << ".end());\n";
                }
                out_ << "            double pos = " << cpp_double_lit(a.quantile_p) << " * double(qv" << ai << ".size() - 1);\n"
                     << "            size_t lo = static_cast<size_t>(std::floor(pos));\n"
                     << "            size_t hi = static_cast<size_t>(std::ceil(pos));\n"
                     << "            if (hi >= qv" << ai << ".size()) hi = qv" << ai << ".size() - 1;\n"
                     << "            a" << ai << " = qv" << ai << "[lo] + (pos - double(lo)) * (qv" << ai << "[hi] - qv" << ai << "[lo]);\n"
                     << "            a" << ai << "_has = 1;\n"
                     << "        }\n";
            }
        }
        out_ << "    }\n";
    }
    out_ << "};\n\n";

    if (!p_.group_keys.empty()) {
        bool all_z = agg_is_all_zero_init();
        out_ << "struct FlatGroupMap {\n"
             << "struct Entry { uint64_t hash = 0; GroupKey key{}; AggState val{}; };\n"
             << "WarpVec<Entry> slots;\n"
             << "Entry* slots_p = nullptr;\n"
             << "size_t count = 0;\n"
             << "size_t mask = 0;\n"
             << "size_t cur_cap = 0;\n\n"
             << "explicit FlatGroupMap(size_t init_cap = 256) {\n"
             << "    reset(init_cap);\n"
             << "}\n"
             << "void reset(size_t init_cap) {\n"
             << "    size_t cap = 16;\n"
             << "    while (cap < init_cap) cap <<= 1;\n";
        if (all_z) {
            out_ << "    if (slots.size() < cap) slots.resize(cap);\n"
                 << "    warp_memset(slots.data(), 0, cap * sizeof(Entry));\n";
        } else {
            out_ << "    slots.assign(cap, Entry{});\n";
        }
        out_ << "    slots_p = slots.data();\n"
             << "    count = 0;\n"
             << "    mask = cap - 1;\n"
             << "    cur_cap = cap;\n"
             << "}\n"
             << "__attribute__((noinline)) void grow() {\n"
             << "    size_t ncap = cur_cap * 2;\n"
             << "    WarpVec<Entry> ns(ncap);\n"
             << "    Entry* __restrict nsp = ns.data();\n"
             << "    Entry* __restrict osp = slots_p;\n"
             << "    size_t nmask = ncap - 1;\n"
             << "    for (size_t i = 0; i < cur_cap; ++i) {\n"
             << "        auto& e = osp[i];\n"
             << "        if (!e.hash) continue;\n"
             << "        size_t idx = e.hash & nmask;\n"
             << "        while (nsp[idx].hash) idx = (idx + 1) & nmask;\n"
             << "        nsp[idx] = warp_move(e);\n"
             << "    }\n"
             << "    slots.swap(ns);\n"
             << "    slots_p = slots.data();\n"
             << "    mask = nmask;\n"
             << "    cur_cap = ncap;\n"
             << "}\n"
             << "inline AggState& get_or_insert(const GroupKey& k, uint64_t h) {\n"
             << "    if ((count + 1) * 10 >= cur_cap * 7) [[unlikely]] grow();\n"
             << "    Entry* __restrict sp = slots_p;\n"
             << "    size_t idx = h & mask;\n"
             << "    while (true) {\n"
             << "        if (!sp[idx].hash) {\n"
             << "            sp[idx].hash = h;\n"
             << "            sp[idx].key = k;\n"
             << "            ++count;\n"
             << "            return sp[idx].val;\n"
             << "        }\n"
             << "        if (sp[idx].hash == h && sp[idx].key == k) [[likely]] return sp[idx].val;\n"
             << "        idx = (idx + 1) & mask;\n"
             << "    }\n"
             << "}\n"
             << "};\n";
        if (use_spillable_radix_agg()) {
            if (use_radix_rle()) {
                out_ << "struct RadixItem {\n    uint64_t hash;\n    GroupKey key;\n    AggState val;\n};\n\n";
            } else {
                auto is_dvec = [](const AggSpec& a) -> bool {
                    return a.distinct && a.arg &&
                           (a.func == "SUM" || a.func == "AVG" || a.func == "COUNT" ||
                            a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" ||
                            a.func == "VAR_SAMP" || a.func == "VAR_POP");
                };
                out_ << "struct RadixItem {\n    uint64_t hash = 0;\n    GroupKey key{};\n";
                for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                    const auto& a = p_.aggregates[ai];
                    if (is_dvec(a)) {
                        out_ << "    " << cpp_type_name(a.arg->dtype) << " v" << ai << "{};\n";
                        if (a.arg->nullable || a.filter != nullptr) out_ << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                        if (!agg_has_own_cnt(ai)) continue;
                        if (a.filter != nullptr || (a.arg && a.arg->nullable)) out_ << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.func == "SUM") {
                        if (!agg_has_own_sum(ai)) continue;
                        bool fits64 = is_scaled_i128_agg(ai) && ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                        std::string vct = is_scaled_i128_agg(ai) ? (fits64 ? "int64_t" : "__int128") : cpp_type_name(a.arg->dtype);
                        out_ << "    " << vct << " v" << ai << "{};\n";
                        if (a.arg->nullable || a.filter != nullptr) out_ << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.func == "AVG") {
                        if (!agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
                        if (agg_has_own_sum(ai)) {
                            bool fits64 = is_scaled_i128_agg(ai) && ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                            std::string vct = is_scaled_i128_agg(ai) ? (fits64 ? "int64_t" : "__int128") : cpp_type_name(a.arg->dtype);
                            out_ << "    " << vct << " v" << ai << "{};\n";
                        }
                        if (a.arg->nullable || a.filter != nullptr) out_ << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.func == "STRING_AGG") {
                        out_ << "    GSView v" << ai << "{};\n    GSView s" << ai << "{};\n    uint8_t vv" << ai << " = 0;\n";
                        for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                            WarpType odt = a.order_by[ok_i].expr->dtype;
                            out_ << "    " << (odt == WarpType::DICT_STRING ? "GSView" : cpp_type_name(odt)) << " ok" << ai << "_" << ok_i << "{};\n";
                            if (a.order_by[ok_i].expr->nullable) out_ << "    uint8_t okv" << ai << "_" << ok_i << " = 0;\n";
                        }
                    } else if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
                        out_ << "    WarpNested v" << ai << "{};\n    uint8_t vv" << ai << " = 0;\n";
                        for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                            WarpType odt = a.order_by[ok_i].expr->dtype;
                            out_ << "    " << (odt == WarpType::DICT_STRING ? "GSView" : cpp_type_name(odt)) << " ok" << ai << "_" << ok_i << "{};\n";
                            if (a.order_by[ok_i].expr->nullable) out_ << "    uint8_t okv" << ai << "_" << ok_i << " = 0;\n";
                        }
                    } else if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
                        out_ << "    " << cpp_type_name(a.dtype) << " v" << ai << "{};\n"
                             << "    " << cpp_type_name(a.arg2->dtype) << " o" << ai << "{};\n"
                             << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.func == "CPP_UDAF") {
                        for (size_t k = 0; k < a.udaf_args.size(); ++k) {
                            out_ << "    " << cpp_type_name(a.udaf->args[k].second) << " u" << ai << "_" << k << "{};\n";
                        }
                        out_ << "    uint8_t uv" << ai << " = 0;\n";
                    } else if (a.arg) {
                        std::string vct = cpp_type_name(a.arg->dtype);
                        out_ << "    " << vct << " v" << ai << "{};\n";
                        if (a.arg->nullable || a.filter != nullptr) out_ << "    uint8_t vv" << ai << " = 0;\n";
                    } else if (a.filter != nullptr) {
                        out_ << "    uint8_t vv" << ai << " = 0;\n";
                    }
                }
                for (int32_t fds : p_.fd_tracked_slots) {
                    out_ << "    int32_t fd_r_" << fds << " = -1;\n";
                }
                out_ << "};\n\n";
                if (can_spill_radix() && radix_item_has_varlen()) {
                    auto emit_rw = [&](bool is_write) {
                        out_ << "static bool " << (is_write ? "radix_write_item(WarpSpillWriter& rw, const RadixItem& ri)"
                                                            : "radix_read_item(WarpSpillReader& rw, RadixItem& ri)") << " {\n";
                        if (!is_write) out_ << "    ri = RadixItem{};\n";
                        out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.hash)) return false;\n";
                        for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
                            const auto& g = std::get<1>(p_.group_keys[ki]);
                            if (g->nullable) {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.key.kv" << ki << ")) return false;\n"
                                     << "    if (ri.key.kv" << ki << ") {\n";
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.key.k" + std::to_string(ki), g->dtype, "        ");
                                else emit_spill_read_val(out_, "rw", "ri.key.k" + std::to_string(ki), g->dtype, "        ");
                                out_ << "    }\n";
                            } else {
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.key.k" + std::to_string(ki), g->dtype, "    ");
                                else emit_spill_read_val(out_, "rw", "ri.key.k" + std::to_string(ki), g->dtype, "    ");
                            }
                        }
                        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                            const auto& a = p_.aggregates[ai];
                            std::string aid = std::to_string(ai);
                            if (is_dvec(a)) {
                                bool hv = (a.arg->nullable || a.filter != nullptr);
                                if (hv) out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.v" + aid, a.arg->dtype, hv ? "        " : "    ");
                                else emit_spill_read_val(out_, "rw", "ri.v" + aid, a.arg->dtype, hv ? "        " : "    ");
                                if (hv) out_ << "    }\n";
                            } else if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                                if (!agg_has_own_cnt(ai)) continue;
                                if (a.filter != nullptr || (a.arg && a.arg->nullable)) {
                                    out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n";
                                }
                            } else if (a.func == "SUM") {
                                if (!agg_has_own_sum(ai)) continue;
                                bool hv = (a.arg->nullable || a.filter != nullptr);
                                WarpType vt = is_scaled_i128_agg(ai) ? WarpType::INT64 : a.arg->dtype;
                                if (hv) out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.v" + aid, vt, hv ? "        " : "    ");
                                else emit_spill_read_val(out_, "rw", "ri.v" + aid, vt, hv ? "        " : "    ");
                                if (hv) out_ << "    }\n";
                            } else if (a.func == "AVG") {
                                if (!agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
                                bool hv = (a.arg->nullable || a.filter != nullptr);
                                if (hv) out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n";
                                if (agg_has_own_sum(ai)) {
                                    WarpType vt = is_scaled_i128_agg(ai) ? WarpType::INT64 : a.arg->dtype;
                                    if (hv) out_ << "    if (ri.vv" << aid << ") {\n";
                                    if (is_write) emit_spill_write_val(out_, "rw", "ri.v" + aid, vt, hv ? "        " : "    ");
                                    else emit_spill_read_val(out_, "rw", "ri.v" + aid, vt, hv ? "        " : "    ");
                                    if (hv) out_ << "    }\n";
                                }
                            } else if (a.func == "STRING_AGG") {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) {
                                    emit_spill_write_val(out_, "rw", "ri.v" + aid, WarpType::GERMAN_STRING, "        ");
                                    emit_spill_write_val(out_, "rw", "ri.s" + aid, WarpType::GERMAN_STRING, "        ");
                                } else {
                                    emit_spill_read_val(out_, "rw", "ri.v" + aid, WarpType::GERMAN_STRING, "        ");
                                    emit_spill_read_val(out_, "rw", "ri.s" + aid, WarpType::GERMAN_STRING, "        ");
                                }
                                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                                    WarpType odt = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING) ? WarpType::GERMAN_STRING : a.order_by[ok_i].expr->dtype;
                                    std::string kf = "ri.ok" + aid + "_" + std::to_string(ok_i);
                                    if (a.order_by[ok_i].expr->nullable) {
                                        std::string kvf = "ri.okv" + aid + "_" + std::to_string(ok_i);
                                        out_ << "        if (!rw." << (is_write ? "write_pod" : "read_pod") << "(" << kvf << ")) return false;\n        if (" << kvf << ") {\n";
                                        if (is_write) emit_spill_write_val(out_, "rw", kf, odt, "            ");
                                        else emit_spill_read_val(out_, "rw", kf, odt, "            ");
                                        out_ << "        }\n";
                                    } else {
                                        if (is_write) emit_spill_write_val(out_, "rw", kf, odt, "        ");
                                        else emit_spill_read_val(out_, "rw", kf, odt, "        ");
                                    }
                                }
                                out_ << "    }\n";
                            } else if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.v" + aid, WarpType::LIST, "        ");
                                else emit_spill_read_val(out_, "rw", "ri.v" + aid, WarpType::LIST, "        ");
                                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                                    WarpType odt = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING) ? WarpType::GERMAN_STRING : a.order_by[ok_i].expr->dtype;
                                    std::string kf = "ri.ok" + aid + "_" + std::to_string(ok_i);
                                    if (a.order_by[ok_i].expr->nullable) {
                                        std::string kvf = "ri.okv" + aid + "_" + std::to_string(ok_i);
                                        out_ << "        if (!rw." << (is_write ? "write_pod" : "read_pod") << "(" << kvf << ")) return false;\n        if (" << kvf << ") {\n";
                                        if (is_write) emit_spill_write_val(out_, "rw", kf, odt, "            ");
                                        else emit_spill_read_val(out_, "rw", kf, odt, "            ");
                                        out_ << "        }\n";
                                    } else {
                                        if (is_write) emit_spill_write_val(out_, "rw", kf, odt, "        ");
                                        else emit_spill_read_val(out_, "rw", kf, odt, "        ");
                                    }
                                }
                                out_ << "    }\n";
                            } else if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) {
                                    emit_spill_write_val(out_, "rw", "ri.v" + aid, a.dtype, "        ");
                                    emit_spill_write_val(out_, "rw", "ri.o" + aid, a.arg2->dtype, "        ");
                                } else {
                                    emit_spill_read_val(out_, "rw", "ri.v" + aid, a.dtype, "        ");
                                    emit_spill_read_val(out_, "rw", "ri.o" + aid, a.arg2->dtype, "        ");
                                }
                                out_ << "    }\n";
                            } else if (a.func == "CPP_UDAF") {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.uv" << aid << ")) return false;\n    if (ri.uv" << aid << ") {\n";
                                for (size_t k = 0; k < a.udaf_args.size(); ++k) {
                                    std::string uf = "ri.u" + aid + "_" + std::to_string(k);
                                    if (is_write) emit_spill_write_val(out_, "rw", uf, a.udaf->args[k].second, "        ");
                                    else emit_spill_read_val(out_, "rw", uf, a.udaf->args[k].second, "        ");
                                }
                                out_ << "    }\n";
                            } else if (a.arg) {
                                bool hv = (a.arg->nullable || a.filter != nullptr);
                                if (hv) out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n    if (ri.vv" << aid << ") {\n";
                                if (is_write) emit_spill_write_val(out_, "rw", "ri.v" + aid, a.arg->dtype, hv ? "        " : "    ");
                                else emit_spill_read_val(out_, "rw", "ri.v" + aid, a.arg->dtype, hv ? "        " : "    ");
                                if (hv) out_ << "    }\n";
                            } else if (a.filter != nullptr) {
                                out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.vv" << aid << ")) return false;\n";
                            }
                        }
                        for (int32_t fds : p_.fd_tracked_slots) {
                            out_ << "    if (!rw." << (is_write ? "write_pod" : "read_pod") << "(ri.fd_r_" << fds << ")) return false;\n";
                        }
                        out_ << "    return true;\n}\n";
                    };
                    emit_rw(true);
                    emit_rw(false);
                }
            }
        }
    }
}

bool Codegen::use_radix_rle() const {
    if (p_.memory_limit_bytes > 0 || has_full_or_right_join()) return false;
    for (const auto& a : p_.aggregates) {
        if (a.func == "CPP_UDAF") return false;
    }
    return p_.group_keys.size() == 1 && is_integer(std::get<1>(p_.group_keys[0])->dtype);
}

void Codegen::emit_window_structs() {
    // WinRow stores compact 32-bit base row indices (per table slot) + evaluated window inputs/results
    out_ << "struct WinRow {\n";
    out_ << "    int32_t r0 = 0;\n";
    for (size_t j = 0; j < p_.joins.size(); ++j) {
        out_ << "    int32_t r" << (j + 1) << " = -1;\n";
    }
    for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
        const auto& ws = p_.windows[wi];
        out_ << "    " << cpp_type_name(ws.dtype) << " w" << wi << "{};\n";
        if (ws.nullable) out_ << "    uint8_t wv" << wi << " = 0;\n";
        // Store pre-evaluated partition keys, order keys, and arg for fast sorting & zero re-eval
        for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
            out_ << "    " << cpp_type_name(ws.partition_by[pi]->dtype) << " wp" << wi << "_" << pi << "{};\n";
            if (ws.partition_by[pi]->nullable) out_ << "    uint8_t wpv" << wi << "_" << pi << " = 0;\n";
        }
        for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
            out_ << "    " << cpp_type_name(ws.order_by[oi].expr->dtype) << " wo" << wi << "_" << oi << "{};\n";
            if (ws.order_by[oi].expr->nullable) out_ << "    uint8_t wov" << wi << "_" << oi << " = 0;\n";
        }
        if (ws.arg) {
            out_ << "    " << cpp_type_name(ws.arg->dtype) << " wa" << wi << "{};\n";
            if (ws.arg->nullable) out_ << "    uint8_t wav" << wi << " = 0;\n";
        }
        if (ws.default_expr) {
            out_ << "    " << cpp_type_name(ws.default_expr->dtype) << " wd" << wi << "{};\n";
            if (ws.default_expr->nullable) out_ << "    uint8_t wdv" << wi << " = 0;\n";
        }
    }
    out_ << "};\n\n";
}

void Codegen::emit_agg_update_lines(std::vector<std::string>& stmts, const std::string& target_var, const std::string& ind) {
    std::unordered_map<std::string, std::string> sc_cse;
    std::unordered_map<std::string, std::pair<std::string, std::string>> row_cse;
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        std::string aid = std::to_string(ai);
        if (a.func == "COUNT_STAR") {
            if (!agg_has_own_cnt(ai)) continue;
        } else if (a.func == "COUNT") {
            if (!agg_has_own_cnt(ai)) continue;
        } else if (a.func == "SUM") {
            if (!agg_has_own_sum(ai)) continue;
        } else if (a.func == "AVG") {
            if (!agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
        }
        std::string cur_ind = ind;
        auto* use_sc_cse = a.filter ? nullptr : &sc_cse;
        auto* use_row_cse = a.filter ? nullptr : &row_cse;
        if (a.filter) {
            std::vector<std::string> fsub;
            auto [fv, fok] = emit_expr(a.filter, fsub);
            for (const auto& s : fsub) stmts.push_back(cur_ind + s);
            stmts.push_back(cur_ind + "if ((" + fok + ") && ((" + fv + ") != 0)) {");
            cur_ind += "    ";
        }
        if (a.func == "COUNT_STAR") {
            stmts.push_back(cur_ind + target_var + ".a" + aid + " += 1;");
            if (a.filter) stmts.push_back(ind + "}");
            continue;
        }
        if (a.func == "CPP_UDAF") {
            std::vector<std::string> sub;
            std::vector<std::string> uvals;
            std::string all_ok = "true";
            for (size_t k = 0; k < a.udaf_args.size(); ++k) {
                auto [uv, uok] = emit_expr(a.udaf_args[k], sub, "i", "st", "gk", "wr", use_row_cse);
                std::string ct = cpp_type_name(a.udaf->args[k].second);
                uvals.push_back(a.udaf->args[k].second == WarpType::GERMAN_STRING ? uv : ("static_cast<" + ct + ">(" + uv + ")"));
                if (uok != "true") {
                    if (all_ok == "true") all_ok = "(" + uok + ")";
                    else all_ok += " && (" + uok + ")";
                }
            }
            for (const auto& s : sub) stmts.push_back(cur_ind + s);
            std::string call = a.udaf->cpp_fn_name + "::update(" + target_var + ".a" + aid + "_udaf";
            for (const auto& uv : uvals) call += ", " + uv;
            call += "); " + target_var + ".a" + aid + "_has = 1;";
            if (all_ok != "true") {
                stmts.push_back(cur_ind + "if (" + all_ok + ") { " + call + " }");
            } else {
                stmts.push_back(cur_ind + call);
            }
            if (a.filter) stmts.push_back(ind + "}");
            continue;
        }
        if (is_scaled_i128_agg(ai)) {
            std::vector<std::string> sub;
            std::string scast = (ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0) ? "int64_t" : "__int128";
            if (a.func == "SUM") {
                std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], sub, "i", scaled_agg_wide_[ai] != 0, use_sc_cse);
                for (const auto& s : sub) stmts.push_back(cur_ind + s);
                if (a.dtype == WarpType::DECIMAL128 && scast == "__int128") {
                    stmts.push_back(cur_ind + "warp_checked_add_dec128(" + target_var + ".a" + aid + ", static_cast<__int128>(" + av + "));");
                } else {
                    stmts.push_back(cur_ind + target_var + ".a" + aid + " += static_cast<" + scast + ">(" + av + ");");
                }
                if (!agg_elides_has(ai)) stmts.push_back(cur_ind + target_var + ".a" + aid + "_has = 1;");
            } else {
                if (agg_has_own_sum(ai)) {
                    std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], sub, "i", scaled_agg_wide_[ai] != 0, use_sc_cse);
                    for (const auto& s : sub) stmts.push_back(cur_ind + s);
                    stmts.push_back(cur_ind + target_var + ".a" + aid + "_isum += static_cast<" + scast + ">(" + av + ");");
                }
                if (agg_has_own_cnt(ai)) stmts.push_back(cur_ind + target_var + ".a" + aid + "_cnt += 1;");
            }
            if (a.filter) stmts.push_back(ind + "}");
            continue;
        }
        if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
            std::vector<std::string> sub;
            auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", use_row_cse);
            for (const auto& s : sub) stmts.push_back(cur_ind + s);
            std::string dref;
            size_t dlen = 0;
            if (a.arg->dtype == WarpType::DICT_STRING) {
                int32_t did = dict_id_for(a.arg);
                if (did >= 0) {
                    dref = "kColDictStr_" + std::to_string(did);
                    dlen = dict_table_lens_[static_cast<size_t>(did)];
                }
            }
            std::string wnv = emit_wrap_to_wn(av, aok, a.arg->dtype, dref, dlen, a.arg->decimal_scale);
            if (!a.order_by.empty()) {
                std::string oi_v = fresh("oi");
                stmts.push_back(cur_ind + "AggState::OrdItem_" + aid + " " + oi_v + "{}; " + oi_v + ".val = " + wnv + ";");
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    std::vector<std::string> osub;
                    auto [okv, okok] = emit_expr(a.order_by[ok_i].expr, osub, "i", "st", "gk", "wr", use_row_cse);
                    for (const auto& s : osub) stmts.push_back(cur_ind + s);
                    std::string ocv = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING)
                        ? as_gs(a.order_by[ok_i].expr, okv)
                        : (is_gs_backed(a.order_by[ok_i].expr->dtype)
                               ? okv
                               : ("static_cast<" + std::string(cpp_type_name(a.order_by[ok_i].expr->dtype)) + ">(" + okv + ")"));
                    if (a.order_by[ok_i].expr->nullable) {
                        stmts.push_back(cur_ind + oi_v + ".kv" + std::to_string(ok_i) + " = (" + okok + ") ? 1U : 0U;");
                        stmts.push_back(cur_ind + "if (" + oi_v + ".kv" + std::to_string(ok_i) + ") " + oi_v + ".k" + std::to_string(ok_i) + " = " + ocv + ";");
                    } else {
                        stmts.push_back(cur_ind + oi_v + ".k" + std::to_string(ok_i) + " = " + ocv + ";");
                    }
                }
                stmts.push_back(cur_ind + target_var + ".a" + aid + "_oitems.push_back(warp_move(" + oi_v + ")); " + target_var + ".a" + aid + "_has = 1;");
            } else {
                stmts.push_back(cur_ind + target_var + ".a" + aid + "_items.push_back(" + wnv + "); " + target_var + ".a" + aid + "_has = 1;");
            }
            if (a.filter) stmts.push_back(ind + "}");
            continue;
        }
        if (a.func == "COUNT" && !a.distinct && a.arg && a.arg->kind == ExprIR::Kind::ColRef) {
            std::string vc = emit_col_valid_only(a.arg, "i");
            if (vc == "true") stmts.push_back(cur_ind + target_var + ".a" + aid + " += 1;");
            else stmts.push_back(cur_ind + "if (" + vc + ") " + target_var + ".a" + aid + " += 1;");
            if (a.filter) stmts.push_back(ind + "}");
            continue;
        }
        std::vector<std::string> sub;
        auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", use_row_cse);
        for (const auto& s : sub) stmts.push_back(cur_ind + s);
        std::string in2 = cur_ind;
        if (aok != "true") { stmts.push_back(cur_ind + "if (" + aok + ") {"); in2 = cur_ind + "    "; }
        if (a.distinct && (a.func == "SUM" || a.func == "AVG" || a.func == "COUNT" ||
                           a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" ||
                           a.func == "VAR_SAMP" || a.func == "VAR_POP")) {
            std::string cv = (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype))
                ? av
                : ("static_cast<" + std::string(cpp_type_name(a.arg->dtype)) + ">(" + av + ")");
            stmts.push_back(in2 + target_var + ".a" + aid + "_dvals.push_back(" + cv + ");");
        } else if (a.func == "COUNT") {
            stmts.push_back(in2 + target_var + ".a" + aid + " += 1;");
        } else if (a.func == "SUM") {
            if (a.dtype == WarpType::DECIMAL128) {
                stmts.push_back(in2 + "warp_checked_add_dec128(" + target_var + ".a" + aid + ", static_cast<__int128>(" + av + "));");
            } else {
                stmts.push_back(in2 + target_var + ".a" + aid + " += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ");");
            }
            if (!agg_elides_has(ai)) stmts.push_back(in2 + target_var + ".a" + aid + "_has = 1;");
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (a.arg && is_decimal(a.arg->dtype)) {
                    stmts.push_back(in2 + target_var + ".a" + aid + "_isum += static_cast<__int128>(" + av + ");");
                } else {
                    stmts.push_back(in2 + target_var + ".a" + aid + "_sum += double(" + av + ");");
                }
            }
            if (agg_has_own_cnt(ai)) stmts.push_back(in2 + target_var + ".a" + aid + "_cnt += 1;");
        } else if (a.func == "MIN") {
            std::string v = fresh("mn");
            std::string cv = is_gs_backed(a.dtype) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
            stmts.push_back(in2 + std::string(cpp_type_name(a.dtype)) + " " + v + " = " + cv + ";");
            stmts.push_back(in2 + "if (!" + target_var + ".a" + aid + "_has || " + lt_expr(v, target_var + ".a" + aid, a.dtype) + ") { " + target_var + ".a" + aid + " = " + v + "; " + target_var + ".a" + aid + "_has = 1; }");
        } else if (a.func == "MAX") {
            std::string v = fresh("mx");
            std::string cv = is_gs_backed(a.dtype) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
            stmts.push_back(in2 + std::string(cpp_type_name(a.dtype)) + " " + v + " = " + cv + ";");
            stmts.push_back(in2 + "if (!" + target_var + ".a" + aid + "_has || " + gt_expr(v, target_var + ".a" + aid, a.dtype) + ") { " + target_var + ".a" + aid + " = " + v + "; " + target_var + ".a" + aid + "_has = 1; }");
        } else if (a.func == "COUNT_DISTINCT") {
            std::string cv = (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) ? av : ("static_cast<" + std::string(cpp_type_name(a.arg->dtype)) + ">(" + av + ")");
            if (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) {
                stmts.push_back(in2 + target_var + ".a" + aid + "_vals.push_back(" + cv + ");");
            } else {
                stmts.push_back(in2 + target_var + ".a" + aid + "_add(" + cv + ");");
            }
        } else if (a.func == "STRING_AGG") {
            std::vector<std::string> sub2;
            auto [sv, sok] = emit_expr(a.arg2, sub2);
            for (const auto& s : sub2) stmts.push_back(in2 + s);
            std::string gval = as_gs(a.arg, av);
            if (!a.order_by.empty()) {
                std::string oi_v = fresh("oi");
                stmts.push_back(in2 + "if (" + sok + ") {");
                stmts.push_back(in2 + "    AggState::OrdItem_" + aid + " " + oi_v + "{}; " + oi_v + ".val = " + gval + ";");
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    std::vector<std::string> osub;
                    auto [okv, okok] = emit_expr(a.order_by[ok_i].expr, osub, "i", "st", "gk", "wr", use_row_cse);
                    for (const auto& s : osub) stmts.push_back(in2 + "    " + s);
                    std::string ocv = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING)
                        ? as_gs(a.order_by[ok_i].expr, okv)
                        : (is_gs_backed(a.order_by[ok_i].expr->dtype)
                               ? okv
                               : ("static_cast<" + std::string(cpp_type_name(a.order_by[ok_i].expr->dtype)) + ">(" + okv + ")"));
                    if (a.order_by[ok_i].expr->nullable) {
                        stmts.push_back(in2 + "    " + oi_v + ".kv" + std::to_string(ok_i) + " = (" + okok + ") ? 1U : 0U;");
                        stmts.push_back(in2 + "    if (" + oi_v + ".kv" + std::to_string(ok_i) + ") " + oi_v + ".k" + std::to_string(ok_i) + " = " + ocv + ";");
                    } else {
                        stmts.push_back(in2 + "    " + oi_v + ".k" + std::to_string(ok_i) + " = " + ocv + ";");
                    }
                }
                stmts.push_back(in2 + "    " + target_var + ".a" + aid + "_oitems.push_back(" + oi_v + "); if (!" + target_var + ".a" + aid + "_has) { " + target_var + ".a" + aid + "_sep = " + sv + "; " + target_var + ".a" + aid + "_has = 1; }");
                stmts.push_back(in2 + "}");
            } else {
                stmts.push_back(in2 + "if (" + sok + ") { " + target_var + ".a" + aid + "_parts.push_back(" + gval + "); if (!" + target_var + ".a" + aid + "_has) { " + target_var + ".a" + aid + "_sep = " + sv + "; " + target_var + ".a" + aid + "_has = 1; } }");
            }
        } else if (a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" || a.func == "VAR_SAMP" || a.func == "VAR_POP") {
            std::string xv = fresh("wx"), d1 = fresh("wd1"), d2 = fresh("wd2");
            std::string dex = is_decimal(a.arg->dtype) ? ("(static_cast<double>(" + av + ") / " + cpp_double_lit(std::pow(10.0, a.arg->decimal_scale)) + ")") : ("double(" + av + ")");
            stmts.push_back(in2 + "double " + xv + " = " + dex + "; " + target_var + ".a" + aid + "_cnt += 1; double " + d1 + " = " + xv + " - " + target_var + ".a" + aid + "_mean; " + target_var + ".a" + aid + "_mean += " + d1 + " / double(" + target_var + ".a" + aid + "_cnt); double " + d2 + " = " + xv + " - " + target_var + ".a" + aid + "_mean; " + target_var + ".a" + aid + "_m2 += " + d1 + " * " + d2 + ";");
        } else if (a.func == "QUANTILE") {
            std::string dex = is_decimal(a.arg->dtype) ? ("(static_cast<double>(" + av + ") / " + cpp_double_lit(std::pow(10.0, a.arg->decimal_scale)) + ")") : ("double(" + av + ")");
            stmts.push_back(in2 + target_var + ".a" + aid + "_vals.push_back(" + dex + ");");
        } else if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
            std::vector<std::string> sub2;
            auto [ov, ook] = emit_expr(a.arg2, sub2);
            for (const auto& s : sub2) stmts.push_back(in2 + s);
            std::string v1 = fresh("amv"), o1 = fresh("amo");
            std::string cv = (a.dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
            std::string co = (a.arg2->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(a.arg2->dtype)) + ">(" + ov + ")");
            std::string cmp = (a.func == "ARG_MAX") ? gt_expr(o1, target_var + ".a" + aid + "_ord", a.arg2->dtype)
                                                    : lt_expr(o1, target_var + ".a" + aid + "_ord", a.arg2->dtype);
            stmts.push_back(in2 + "if (" + ook + ") { " + std::string(cpp_type_name(a.dtype)) + " " + v1 + " = " + cv + "; " + std::string(cpp_type_name(a.arg2->dtype)) + " " + o1 + " = " + co + "; if (!" + target_var + ".a" + aid + "_has || " + cmp + ") { " + target_var + ".a" + aid + " = " + v1 + "; " + target_var + ".a" + aid + "_ord = " + o1 + "; " + target_var + ".a" + aid + "_has = 1; } }");
        } else if (a.func == "FIRST") {
            std::string cv = (a.dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
            stmts.push_back(in2 + "if (!" + target_var + ".a" + aid + "_has) { " + target_var + ".a" + aid + " = " + cv + "; " + target_var + ".a" + aid + "_has = 1; }");
        } else if (a.func == "LAST") {
            std::string cv = (a.dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
            stmts.push_back(in2 + target_var + ".a" + aid + " = " + cv + "; " + target_var + ".a" + aid + "_has = 1;");
        }
        if (aok != "true") stmts.push_back(cur_ind + "}");
        if (a.filter) stmts.push_back(ind + "}");
    }
    if (!p_.fd_tracked_slots.empty()) {
        std::string fdu = ind + "if (!" + target_var + ".fd_has) { " + target_var + ".fd_has = 1;";
        for (int32_t fds : p_.fd_tracked_slots) {
            std::string rv = (fds == 0) ? "i" : ("r_" + std::to_string(fds));
            fdu += " " + target_var + ".fd_r_" + std::to_string(fds) + " = static_cast<int32_t>(" + rv + ");";
        }
        fdu += " }";
        stmts.push_back(fdu);
    }
}

void Codegen::emit_thread_launch() {
    out_ << "    warp_parallel(nthreads, worker);\n";
}

void Codegen::emit_fast_4way_global_agg() {
    const bool use_scratch_locals = (opts_.emit_jit_entry && agg_is_all_zero_init());
    const bool raw_next_rg = (emit_zero_hdr() && !needs_.needs_atomic);
    int intvec_bits = 0;
    const bool use_intvec = can_use_intvec_global_agg(intvec_bits);

    out_ << "    struct alignas(64) PadAgg { AggState st; };\n";
    if (use_scratch_locals) {
        out_ << "    PadAgg* __restrict locals = static_cast<PadAgg*>(warpdb_host_scratch_calloc(ctx->out_handle, 0U, static_cast<size_t>(nthreads) * sizeof(PadAgg), 64ULL));\n"
             << "    bool locals_heap = false;\n"
             << "    if (!locals) [[unlikely]] {\n"
             << "        if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); }\n"
             << "        else { locals = static_cast<PadAgg*>(warpdb_host_calloc(static_cast<size_t>(nthreads), sizeof(PadAgg))); locals_heap = (locals != nullptr); }\n"
             << "    }\n";
    } else {
        out_ << "    WarpVec<PadAgg> locals(nthreads);\n";
    }
    if (raw_next_rg) out_ << "    size_t next_rg = 0;\n";
    else out_ << "    WarpAtomic<size_t> next_rg{0};\n";
    out_ << "    auto worker = [&](unsigned tid) {\n";
    if (use_scratch_locals) out_ << "        if (!locals || warp_has_io_error()) return;\n";
    out_ << "        AggState st{};\n";
    emit_hoist_worker_ptrs("        ", true);

    if (use_intvec) {
        const auto& a = p_.aggregates[0];
        const bool is_cnt = (a.func == "COUNT_STAR" || a.func == "COUNT");
        if (is_cnt) {
            out_ << "        int64_t c0_tot = 0;\n";
        } else {
            out_ << "        int64_t s0_tot = 0;\n";
            if (!agg_elides_has(0)) out_ << "        int32_t h0_tot = 0;\n";
        }
        out_ << "        for (;;) {\n";
        emit_morsel_bounds("            ", raw_next_rg);
        if (is_cnt && intvec_bits == 32) {
            std::vector<std::string> fs;
            auto [fv, _] = emit_expr(p_.probe_filter, fs, "i", "st", "gk", "wr", nullptr, true);
            out_ << "            for (int64_t _b = lo; _b < hi; _b += static_cast<int64_t>(1073741824LL)) {\n"
                 << "                int64_t _bhi = warp_min<int64_t>(hi, _b + static_cast<int64_t>(1073741824LL));\n"
                 << "                int32_t _mc = 0;\n"
                 << "                for (int64_t i = _b; i < _bhi; ++i) {\n";
            for (const auto& s : fs) out_ << "                    " << s << "\n";
            out_ << "                    if (" << fv << ") _mc += 1;\n"
                 << "                }\n"
                 << "                c0_tot += static_cast<int64_t>(_mc);\n"
                 << "            }\n";
        } else if (is_cnt) {
            std::vector<std::string> fs;
            auto [fv, _] = emit_expr(p_.probe_filter, fs, "i", "st", "gk", "wr", nullptr, true);
            out_ << "            int64_t _mc = 0;\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
            for (const auto& s : fs) out_ << "                " << s << "\n";
            out_ << "                if (" << fv << ") _mc += 1;\n"
                 << "            }\n"
                 << "            c0_tot += _mc;\n";
        } else {
            std::string col_arr = "s0_c" + std::to_string(a.arg->col_index);
            out_ << "            int64_t _ms = 0;\n";
            if (p_.probe_filter) {
                std::vector<std::string> fs;
                auto [fv, _] = emit_expr(p_.probe_filter, fs, "i", "st", "gk", "wr", nullptr, true);
                out_ << "            for (int64_t i = lo; i < hi; ++i) {\n"
                     << "                int64_t _v = static_cast<int64_t>(" << col_arr << "[i]);\n";
                for (const auto& s : fs) out_ << "                " << s << "\n";
                out_ << "                if (" << fv << ") _ms += _v;\n"
                     << "            }\n";
            } else {
                out_ << "            for (int64_t i = lo; i < hi; ++i) {\n"
                     << "                _ms += static_cast<int64_t>(" << col_arr << "[i]);\n"
                     << "            }\n";
                if (!agg_elides_has(0)) out_ << "            if (hi > lo) h0_tot = 1;\n";
            }
            out_ << "            s0_tot += _ms;\n";
        }
        out_ << "        }\n";
        if (is_cnt) {
            out_ << "        st.a0 = c0_tot;\n";
        } else {
            out_ << "        st.a0 = s0_tot;\n";
            if (!agg_elides_has(0)) out_ << "        st.a0_has = h0_tot;\n";
        }
        out_ << "        locals[tid].st = st;\n    };\n";
        emit_thread_launch();
        out_ << "    AggState final_st{};\n"
             << (use_scratch_locals ? "    if (locals && !warp_has_io_error()) for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n    if (locals_heap) warpdb_host_free(locals);\n"
                                    : "    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n");
        if (is_direct_global_agg_jit()) emit_global_agg_direct_jit();
        else emit_global_agg_to_rows();
        return;
    }

    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if (a.func == "COUNT_STAR" || a.func == "COUNT") {
            if (agg_has_own_cnt(ai)) out_ << "        int64_t c" << ai << "_0=0,c" << ai << "_1=0,c" << ai << "_2=0,c" << ai << "_3=0;\n";
        } else if (a.func == "SUM") {
            if (!agg_has_own_sum(ai)) continue;
            if (is_scaled_morsel_i64_agg(ai)) {
                out_ << "        __int128 s" << ai << "_tot = 0;\n";
            } else {
                std::string sum_ct = is_scaled_i128_agg(ai) ? "__int128" : cpp_type_name(a.dtype);
                out_ << "        " << sum_ct << " s" << ai << "_0=0,s" << ai << "_1=0,s" << ai << "_2=0,s" << ai << "_3=0;\n";
            }
            if (!agg_elides_has(ai)) out_ << "        int64_t h" << ai << "_0=0,h" << ai << "_1=0,h" << ai << "_2=0,h" << ai << "_3=0;\n";
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (is_scaled_morsel_i64_agg(ai)) {
                    out_ << "        __int128 s" << ai << "_tot = 0;\n";
                } else if (is_scaled_i128_agg(ai) || (a.arg && is_decimal(a.arg->dtype))) {
                    out_ << "        __int128 s" << ai << "_0=0,s" << ai << "_1=0,s" << ai << "_2=0,s" << ai << "_3=0;\n";
                } else {
                    out_ << "        double s" << ai << "_0=0,s" << ai << "_1=0,s" << ai << "_2=0,s" << ai << "_3=0;\n";
                }
            }
            if (agg_has_own_cnt(ai)) out_ << "        int64_t c" << ai << "_0=0,c" << ai << "_1=0,c" << ai << "_2=0,c" << ai << "_3=0;\n";
        }
    }
    out_ << "        for (;;) {\n";
    emit_morsel_bounds("            ", raw_next_rg);
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if ((a.func == "SUM" || a.func == "AVG") && agg_has_own_sum(ai) && is_scaled_morsel_i64_agg(ai)) {
            out_ << "            int64_t m" << ai << "_0=0,m" << ai << "_1=0,m" << ai << "_2=0,m" << ai << "_3=0;\n";
        }
    }
    out_ << "            int64_t i = lo;\n"
         << "            for (; i + 4 <= hi; i += 4) {\n";
    for (int lane = 0; lane < 4; ++lane) {
        std::string idx = "(i + " + std::to_string(lane) + ")";
        std::vector<std::string> ls;
        std::unordered_map<std::string, std::pair<std::string, std::string>> l_cse;
        std::unordered_map<std::string, std::string> l_sc_cse;
        std::string cvar = "1";
        if (p_.probe_filter) {
            auto [fv, _] = emit_expr(p_.probe_filter, ls, idx, "st", "gk", "wr", &l_cse, true);
            cvar = "_ok_" + std::to_string(lane);
            ls.push_back("int32_t " + cvar + " = (" + fv + ") ? 1 : 0;");
        }
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai) + "_" + std::to_string(lane);
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                if (agg_has_own_cnt(ai)) ls.push_back("c" + aid + " += " + cvar + ";");
            } else if (a.func == "SUM") {
                if (!agg_has_own_sum(ai)) continue;
                if (is_scaled_morsel_i64_agg(ai)) {
                    std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ls, idx, false, &l_sc_cse);
                    if (p_.probe_filter) {
                        ls.push_back("m" + aid + " += " + cvar + " ? (" + av + ") : 0LL;");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += " + cvar + ";");
                    } else {
                        ls.push_back("m" + aid + " += (" + av + ");");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += 1;");
                    }
                } else if (is_scaled_i128_agg(ai)) {
                    std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ls, idx, scaled_agg_wide_[ai] != 0, &l_sc_cse);
                    if (p_.probe_filter) {
                        ls.push_back("s" + aid + " += " + cvar + " ? static_cast<__int128>(" + av + ") : static_cast<__int128>(0);");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += " + cvar + ";");
                    } else {
                        ls.push_back("s" + aid + " += static_cast<__int128>(" + av + ");");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += 1;");
                    }
                } else {
                    auto [av, _] = emit_expr(a.arg, ls, idx, "st", "gk", "wr", &l_cse, true);
                    std::string ct = cpp_type_name(a.dtype);
                    if (p_.probe_filter) {
                        ls.push_back("s" + aid + " += " + cvar + " ? static_cast<" + ct + ">(" + av + ") : " + ct + "(0);");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += " + cvar + ";");
                    } else {
                        ls.push_back("s" + aid + " += static_cast<" + ct + ">(" + av + ");");
                        if (!agg_elides_has(ai)) ls.push_back("h" + aid + " += 1;");
                    }
                }
            } else if (a.func == "AVG") {
                if (agg_has_own_sum(ai)) {
                    if (is_scaled_morsel_i64_agg(ai)) {
                        std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ls, idx, false, &l_sc_cse);
                        if (p_.probe_filter) ls.push_back("m" + aid + " += " + cvar + " ? (" + av + ") : 0LL;");
                        else ls.push_back("m" + aid + " += (" + av + ");");
                    } else if (is_scaled_i128_agg(ai)) {
                        std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ls, idx, scaled_agg_wide_[ai] != 0, &l_sc_cse);
                        if (p_.probe_filter) ls.push_back("s" + aid + " += " + cvar + " ? static_cast<__int128>(" + av + ") : static_cast<__int128>(0);");
                        else ls.push_back("s" + aid + " += static_cast<__int128>(" + av + ");");
                    } else {
                        auto [av, _] = emit_expr(a.arg, ls, idx, "st", "gk", "wr", &l_cse, true);
                        bool dec_avg = (a.arg && is_decimal(a.arg->dtype));
                        if (p_.probe_filter) {
                            if (dec_avg) ls.push_back("s" + aid + " += " + cvar + " ? static_cast<__int128>(" + av + ") : static_cast<__int128>(0);");
                            else ls.push_back("s" + aid + " += " + cvar + " ? double(" + av + ") : 0.0;");
                        } else {
                            if (dec_avg) ls.push_back("s" + aid + " += static_cast<__int128>(" + av + ");");
                            else ls.push_back("s" + aid + " += double(" + av + ");");
                        }
                    }
                }
                if (agg_has_own_cnt(ai)) ls.push_back("c" + aid + " += " + cvar + ";");
            }
        }
        for (const auto& s : ls) out_ << "                " << s << "\n";
    }
    out_ << "            }\n            for (; i < hi; ++i) {\n";
    std::vector<std::string> ts;
    std::unordered_map<std::string, std::pair<std::string, std::string>> t_cse;
    std::unordered_map<std::string, std::string> t_sc_cse;
    if (p_.probe_filter) {
        auto [fv, _] = emit_expr(p_.probe_filter, ts, "i", "st", "gk", "wr", &t_cse, true);
        ts.push_back("if (!(" + fv + ")) continue;");
    }
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if (a.func == "COUNT_STAR" || a.func == "COUNT") {
            if (agg_has_own_cnt(ai)) ts.push_back("c" + std::to_string(ai) + "_0 += 1;");
        } else if (a.func == "SUM") {
            if (!agg_has_own_sum(ai)) continue;
            std::string hupd = agg_elides_has(ai) ? "" : (" h" + std::to_string(ai) + "_0 += 1;");
            if (is_scaled_morsel_i64_agg(ai)) {
                std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ts, "i", false, &t_sc_cse);
                ts.push_back("m" + std::to_string(ai) + "_0 += (" + av + ");" + hupd);
            } else if (is_scaled_i128_agg(ai)) {
                std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ts, "i", scaled_agg_wide_[ai] != 0, &t_sc_cse);
                ts.push_back("s" + std::to_string(ai) + "_0 += static_cast<__int128>(" + av + ");" + hupd);
            } else {
                auto [av, _] = emit_expr(a.arg, ts, "i", "st", "gk", "wr", &t_cse, true);
                ts.push_back("s" + std::to_string(ai) + "_0 += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ");" + hupd);
            }
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (is_scaled_morsel_i64_agg(ai)) {
                    std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ts, "i", false, &t_sc_cse);
                    ts.push_back("m" + std::to_string(ai) + "_0 += (" + av + ");");
                } else if (is_scaled_i128_agg(ai)) {
                    std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], ts, "i", scaled_agg_wide_[ai] != 0, &t_sc_cse);
                    ts.push_back("s" + std::to_string(ai) + "_0 += static_cast<__int128>(" + av + ");");
                } else {
                    auto [av, _] = emit_expr(a.arg, ts, "i", "st", "gk", "wr", &t_cse, true);
                    if (a.arg && is_decimal(a.arg->dtype)) {
                        ts.push_back("s" + std::to_string(ai) + "_0 += static_cast<__int128>(" + av + ");");
                    } else {
                        ts.push_back("s" + std::to_string(ai) + "_0 += double(" + av + ");");
                    }
                }
            }
            if (agg_has_own_cnt(ai)) ts.push_back("c" + std::to_string(ai) + "_0 += 1;");
        }
    }
    for (const auto& s : ts) out_ << "                " << s << "\n";
    out_ << "            }\n";
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if ((a.func == "SUM" || a.func == "AVG") && agg_has_own_sum(ai) && is_scaled_morsel_i64_agg(ai)) {
            out_ << "            s" << ai << "_tot += (static_cast<__int128>(m" << ai << "_0) + static_cast<__int128>(m" << ai << "_1)) + (static_cast<__int128>(m" << ai << "_2) + static_cast<__int128>(m" << ai << "_3));\n";
        }
    }
    out_ << "        }\n";
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if (a.func == "COUNT_STAR" || a.func == "COUNT") {
            if (agg_has_own_cnt(ai)) out_ << "        st.a" << ai << " = c" << ai << "_0+c" << ai << "_1+c" << ai << "_2+c" << ai << "_3;\n";
        } else if (a.func == "SUM") {
            if (!agg_has_own_sum(ai)) continue;
            if (is_scaled_morsel_i64_agg(ai)) out_ << "        st.a" << ai << " = s" << ai << "_tot;\n";
            else out_ << "        st.a" << ai << " = (s" << ai << "_0+s" << ai << "_1)+(s" << ai << "_2+s" << ai << "_3);\n";
            if (!agg_elides_has(ai)) out_ << "        st.a" << ai << "_has = ((h" << ai << "_0|h" << ai << "_1|h" << ai << "_2|h" << ai << "_3)!=0)?1:0;\n";
        } else if (a.func == "AVG") {
            if (agg_has_own_sum(ai)) {
                if (is_scaled_morsel_i64_agg(ai)) out_ << "        st.a" << ai << "_isum = s" << ai << "_tot;\n";
                else if (is_scaled_i128_agg(ai) || (a.arg && is_decimal(a.arg->dtype))) out_ << "        st.a" << ai << "_isum = (s" << ai << "_0+s" << ai << "_1)+(s" << ai << "_2+s" << ai << "_3);\n";
                else out_ << "        st.a" << ai << "_sum = (s" << ai << "_0+s" << ai << "_1)+(s" << ai << "_2+s" << ai << "_3);\n";
            }
            if (agg_has_own_cnt(ai)) out_ << "        st.a" << ai << "_cnt = c" << ai << "_0+c" << ai << "_1+c" << ai << "_2+c" << ai << "_3;\n";
        }
    }
    out_ << (agg_is_all_zero_init() ? "        locals[tid].st = st;\n    };\n" : "        locals[tid].st = warp_move(st);\n    };\n");
    emit_thread_launch();
    out_ << "    AggState final_st{};\n"
         << (use_scratch_locals ? "    if (locals && !warp_has_io_error()) for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n    if (locals_heap) warpdb_host_free(locals);\n"
                                : "    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n");
    if (is_direct_global_agg_jit()) emit_global_agg_direct_jit();
    else emit_global_agg_to_rows();
}

void Codegen::emit_probe_lz4_decls(const std::string& ind) {
    for (int32_t ci : probe_stream_lz4_cols_) {
        out_ << ind << "StrLz4Rg s0_c" << ci << "_rg;\n";
    }
}

void Codegen::emit_probe_lz4_decode(const std::string& ind) {
    for (int32_t ci : probe_stream_lz4_cols_) {
        out_ << ind << "s0_c" << ci << "_rg.decode_rg(s0_c" << ci << "_raw, active_rgs[pos], static_cast<size_t>(hi - lo));\n";
    }
}

void Codegen::emit_general_global_agg() {
    bool has_cd = agg_needs_finalize();
    bool any_morsel_i64 = false;
    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
        const auto& a = p_.aggregates[ai];
        if (!a.distinct && (a.func == "SUM" || a.func == "AVG") && agg_has_own_sum(ai) && is_scaled_morsel_i64_agg(ai)) {
            any_morsel_i64 = true;
        }
    }
    bool has_outer = has_full_or_right_join();
    if (has_outer) any_morsel_i64 = false;
    const bool use_scratch_locals = (opts_.emit_jit_entry && agg_is_all_zero_init());
    const bool raw_next_rg = (emit_zero_hdr() && !needs_.needs_atomic);
    out_ << "    struct alignas(64) PadAgg { AggState st; };\n";
    if (use_scratch_locals) {
        out_ << "    PadAgg* __restrict locals = static_cast<PadAgg*>(warpdb_host_scratch_calloc(ctx->out_handle, 0U, static_cast<size_t>(nthreads) * sizeof(PadAgg), 64ULL));\n"
             << "    bool locals_heap = false;\n"
             << "    if (!locals) [[unlikely]] {\n"
             << "        if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); }\n"
             << "        else { locals = static_cast<PadAgg*>(warpdb_host_calloc(static_cast<size_t>(nthreads), sizeof(PadAgg))); locals_heap = (locals != nullptr); }\n"
             << "    }\n";
    } else {
        out_ << "    WarpVec<PadAgg> locals(nthreads);\n";
    }
    if (raw_next_rg) out_ << "    size_t next_rg = 0;\n";
    else out_ << "    WarpAtomic<size_t> next_rg{0};\n";
    out_ << "    auto worker = [&](unsigned tid) {\n";
    if (use_scratch_locals) out_ << "        if (!locals || warp_has_io_error()) return;\n";
    out_ << "        AggState st{};\n";
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    std::vector<std::string> body;
    std::vector<std::string> m_init, m_flush;
    if (any_morsel_i64) {
        std::unordered_map<std::string, std::string> sc_cse;
        std::unordered_map<std::string, std::pair<std::string, std::string>> row_cse;
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai);
            if ((a.func == "SUM" || a.func == "AVG") && agg_has_own_sum(ai) && is_scaled_morsel_i64_agg(ai)) {
                m_init.push_back("int64_t _mi_" + aid + " = 0;");
                if (a.func == "SUM" && !agg_elides_has(ai)) m_init.push_back("int32_t _mh_" + aid + " = 0;");
                if (a.func == "AVG" && agg_has_own_cnt(ai)) m_init.push_back("int64_t _mc_" + aid + " = 0;");
                std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], body, "i", false, &sc_cse);
                body.push_back("_mi_" + aid + " += (" + av + ");");
                if (a.func == "SUM") {
                    if (!agg_elides_has(ai)) {
                        body.push_back("_mh_" + aid + " = 1;");
                        m_flush.push_back("if (_mh_" + aid + ") { st.a" + aid + " += static_cast<__int128>(_mi_" + aid + "); st.a" + aid + "_has = 1; }");
                    } else {
                        m_flush.push_back("st.a" + aid + " += static_cast<__int128>(_mi_" + aid + ");");
                    }
                } else {
                    m_flush.push_back("st.a" + aid + "_isum += static_cast<__int128>(_mi_" + aid + ");");
                    if (agg_has_own_cnt(ai)) {
                        body.push_back("_mc_" + aid + " += 1;");
                        m_flush.push_back("st.a" + aid + "_cnt += _mc_" + aid + ";");
                    }
                }
            } else {
                if (a.func == "COUNT_STAR") {
                    if (!agg_has_own_cnt(ai)) continue;
                    if (a.filter) {
                        std::vector<std::string> fsub;
                        auto [fv, fok] = emit_expr(a.filter, fsub);
                        for (const auto& s : fsub) body.push_back(s);
                        body.push_back("if ((" + fok + ") && ((" + fv + ") != 0)) st.a" + aid + " += 1;");
                    } else {
                        body.push_back("st.a" + aid + " += 1;");
                    }
                } else if (a.func == "COUNT" && !a.distinct) {
                    if (!agg_has_own_cnt(ai)) continue;
                    if (a.filter) {
                        auto [fv, fok] = emit_expr(a.filter, body);
                        body.push_back("if ((" + fok + ") && ((" + fv + ") != 0)) {");
                        std::vector<std::string> asub;
                        auto [av, aok] = emit_expr(a.arg, asub, "i", "st", "gk", "wr", nullptr);
                        (void)av;
                        for (const auto& s : asub) body.push_back("    " + s);
                        if (aok == "true") body.push_back("    st.a" + aid + " += 1;");
                        else body.push_back("    if (" + aok + ") st.a" + aid + " += 1;");
                        body.push_back("}");
                    } else {
                        auto [av, aok] = emit_expr(a.arg, body, "i", "st", "gk", "wr", &row_cse);
                        (void)av;
                        if (aok == "true") body.push_back("st.a" + aid + " += 1;");
                        else body.push_back("if (" + aok + ") st.a" + aid + " += 1;");
                    }
                } else if ((a.func == "SUM" || a.func == "AVG") && !a.distinct) {
                    if (!agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
                    std::string ind_a;
                    if (a.filter) {
                        auto [fv, fok] = emit_expr(a.filter, body);
                        body.push_back("if ((" + fok + ") && ((" + fv + ") != 0)) {");
                        ind_a = "    ";
                    }
                    if (is_scaled_i128_agg(ai)) {
                        if (agg_has_own_sum(ai)) {
                            std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], body, "i", scaled_agg_wide_[ai] != 0, a.filter ? nullptr : &sc_cse);
                            if (a.func == "SUM") {
                                body.push_back(ind_a + "st.a" + aid + " += static_cast<__int128>(" + av + ");");
                                if (!agg_elides_has(ai)) body.push_back(ind_a + "st.a" + aid + "_has = 1;");
                            } else {
                                body.push_back(ind_a + "st.a" + aid + "_isum += static_cast<__int128>(" + av + ");");
                            }
                        }
                        if (a.func == "AVG" && agg_has_own_cnt(ai)) body.push_back(ind_a + "st.a" + aid + "_cnt += 1;");
                    } else {
                        auto [av, aok] = emit_expr(a.arg, body, "i", "st", "gk", "wr", a.filter ? nullptr : &row_cse);
                        std::string in2 = ind_a;
                        if (aok != "true") { body.push_back(ind_a + "if (" + aok + ") {"); in2 += "    "; }
                        if (a.func == "SUM") {
                            body.push_back(in2 + "st.a" + aid + " += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ");");
                            if (!agg_elides_has(ai)) body.push_back(in2 + "st.a" + aid + "_has = 1;");
                        } else {
                            if (agg_has_own_sum(ai)) {
                                if (a.arg && is_decimal(a.arg->dtype)) body.push_back(in2 + "st.a" + aid + "_isum += static_cast<__int128>(" + av + ");");
                                else body.push_back(in2 + "st.a" + aid + "_sum += double(" + av + ");");
                            }
                            if (agg_has_own_cnt(ai)) body.push_back(in2 + "st.a" + aid + "_cnt += 1;");
                        }
                        if (aok != "true") body.push_back(ind_a + "}");
                    }
                    if (a.filter) body.push_back("}");
                } else {
                    body.clear(); m_init.clear(); m_flush.clear();
                    emit_agg_update_lines(body, "st", "");
                    break;
                }
            }
        }
    } else {
        emit_agg_update_lines(body, "st", "");
    }
    emit_morsel_scan(body, false, m_init, m_flush);
    out_ << (agg_is_all_zero_init() ? "        locals[tid].st = st;\n    };\n" : "        locals[tid].st = warp_move(st);\n    };\n");
    emit_thread_launch();
    out_ << "    AggState final_st{};\n"
         << (use_scratch_locals ? "    if (locals && !warp_has_io_error()) for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n    if (locals_heap) warpdb_host_free(locals);\n"
                                : "    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n");
    if (has_full_or_right_join()) {
        std::vector<std::string> obody;
        obody.push_back("AggState& st = final_st;");
        emit_agg_update_lines(obody, "st", "");
        emit_unmatched_outer_joins(obody, "    ");
    }
    if (has_cd) out_ << "    final_st.finalize();\n";
    if (is_direct_global_agg_jit()) emit_global_agg_direct_jit();
    else emit_global_agg_to_rows();
}

void Codegen::emit_global_agg_direct_jit() {
    out_ << "    double exec_ms = warp_now_ms() - t_exec_start;\n"
         << "    if (!WARP_CANCELLED() && !warp_has_io_error()) {\n";
    bool force_empty = (p_.offset > 0 || (p_.limit.has_value() && *p_.limit == 0));
    out_ << "        bool _emit_row = " << (force_empty ? "false" : "true") << ";\n";
    if (p_.having && !force_empty) {
        std::vector<std::string> hs;
        auto [hv, hok] = emit_expr(p_.having, hs, "0", "final_st");
        for (const auto& s : hs) out_ << "        " << s << "\n";
        out_ << "        if (!((" << hok << ") && ((" << hv << ") != 0))) _emit_row = false;\n";
    }
    if (uses_spill_) {
        out_ << "        warpdb_host_set_meta(ctx->out_handle, _emit_row ? 1LL : 0LL, exec_ms, g_spill_bytes.load(WARP_MO_RELAXED), g_spill_files.load(WARP_MO_RELAXED));\n";
    } else {
        out_ << "        warpdb_host_set_meta(ctx->out_handle, _emit_row ? 1LL : 0LL, exec_ms, 0LL, 0);\n";
    }
    out_ << "        if (_emit_row) {\n";
    for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
        size_t oi = visible_out_indices_[vi];
        const auto& oc = p_.outputs[oi];
        out_ << "            {\n";
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(oc.expr, os, "0", "final_st");
        for (const auto& s : os) out_ << "                " << s << "\n";
        if (oc.expr->nullable) {
            out_ << "                uint8_t _ok = (" << ook << ") ? 1U : 0U;\n";
        }
        if (is_gs_backed(oc.expr->dtype)) {
            out_ << "                GSView _g = " << ov << ";\n"
                 << "                DiskGS _d{};\n"
                 << "                const char* _bp = nullptr;\n"
                 << "                size_t _bl = 0;\n";
            if (oc.expr->nullable) out_ << "                if (_ok) {\n";
            out_ << "                    _d.len = _g.len; _d.prefix = _g.prefix;\n"
                 << "                    if (_g.len <= 12U) { _d.offset = 0; warp_memcpy(_d.inline_tail, _g.inline_tail, 8); }\n"
                 << "                    else { _d.offset = 0; _bp = _g.ptr; _bl = _g.len; }\n";
            if (oc.expr->nullable) out_ << "                }\n";
            out_ << "                warpdb_host_emit_col(ctx->out_handle, " << vi << ", &_d, sizeof(DiskGS), "
                 << (oc.expr->nullable ? "&_ok, 1ULL" : "nullptr, 0ULL") << ", _bp, _bl);\n";
        } else {
            std::string ct = cpp_type_name(oc.expr->dtype);
            out_ << "                " << ct << " _v = static_cast<" << ct << ">(" << ov << ");\n"
                 << "                warpdb_host_emit_col(ctx->out_handle, " << vi << ", &_v, sizeof(" << ct << "), "
                 << (oc.expr->nullable ? "&_ok, 1ULL" : "nullptr, 0ULL") << ", nullptr, 0ULL);\n";
        }
        out_ << "            }\n";
    }
    out_ << "        } else {\n";
    for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
        out_ << "            warpdb_host_emit_col(ctx->out_handle, " << vi << ", nullptr, 0ULL, nullptr, 0ULL, nullptr, 0ULL);\n";
    }
    out_ << "        }\n    }\n";
}

void Codegen::emit_global_agg_to_rows() {
    out_ << "    WarpVec<OutputRow> rows;\n";
    std::string ind = "    ";
    if (p_.having) {
        std::vector<std::string> hs;
        auto [hv, hok] = emit_expr(p_.having, hs, "0", "final_st");
        for (const auto& s : hs) out_ << "    " << s << "\n";
        out_ << "    if ((" << hok << ") && ((" << hv << ") != 0)) {\n";
        ind = "        ";
    }
    out_ << ind << "OutputRow row{};\n";
    for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, "0", "final_st");
        for (const auto& s : os) out_ << ind << s << "\n";
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        out_ << ind << "row.c" << oi << " = " << cv << ";\n";
        if (p_.outputs[oi].expr->nullable) out_ << ind << "row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
    }
    out_ << ind << "rows.push_back(row);\n";
    if (p_.having) out_ << "    }\n";
}

void Codegen::emit_group_entry_to_row(const std::string& ind, int64_t topk_push) {
    bool has_fd_slot0 = false;
    for (int32_t fds : p_.fd_tracked_slots) {
        if (fds == 0) { has_fd_slot0 = true; out_ << ind << "[[maybe_unused]] int64_t i = st.fd_r_0;\n"; }
        else out_ << ind << "[[maybe_unused]] int64_t r_" << fds << " = st.fd_r_" << fds << ";\n";
    }
    const std::string r0_var = has_fd_slot0 ? "i" : "0";
    if (p_.having) {
        std::vector<std::string> hs;
        auto [hv, hok] = emit_expr(p_.having, hs, r0_var, "st", "gk");
        for (const auto& s : hs) out_ << ind << s << "\n";
        out_ << ind << "if (!((" << hok << ") && ((" << hv << ") != 0))) continue;\n";
    }
    out_ << ind << "OutputRow row{};\n";
    for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
        auto lzit = lazy_out_col_.find(oi);
        if (lzit != lazy_out_col_.end()) {
            int32_t ls = lzit->second.first;
            std::string rv = (ls == 0) ? "i" : ("r_" + std::to_string(ls));
            out_ << ind << "row.c" << oi << " = static_cast<int32_t>(" << rv << ");\n";
            continue;
        }
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, r0_var, "st", "gk");
        for (const auto& s : os) out_ << ind << s << "\n";
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        out_ << ind << "row.c" << oi << " = " << cv << ";\n";
        if (p_.outputs[oi].expr->nullable) out_ << ind << "row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
    }
    if (topk_push > 0) {
        out_ << ind << "if (rows.size() < " << topk_push << "ULL) {\n"
             << ind << "    rows.push_back(row);\n"
             << ind << "    if (rows.size() == " << topk_push << "ULL) warp_make_heap(rows.begin(), rows.end(), _tk_cmp);\n"
             << ind << "} else if (_tk_cmp(row, rows.front())) {\n"
             << ind << "    warp_pop_heap(rows.begin(), rows.end(), _tk_cmp); rows.back() = row; warp_push_heap(rows.begin(), rows.end(), _tk_cmp);\n"
             << ind << "}\n";
    } else {
        out_ << ind << "rows.push_back(row);\n";
    }
}

void Codegen::emit_dense_array_group_agg() {
    size_t nk = p_.dense_agg_key_ranges.empty() ? 1 : p_.dense_agg_key_ranges.size();
    std::vector<int64_t> k_los(nk);
    std::vector<uint64_t> k_spans(nk), k_strides(nk, 1ULL);
    uint64_t span = 1;
    if (p_.dense_agg_key_ranges.empty()) {
        k_los[0] = p_.dense_agg_range->first;
        k_spans[0] = static_cast<uint64_t>(p_.dense_agg_range->second) - static_cast<uint64_t>(p_.dense_agg_range->first) + 1ULL;
        span = k_spans[0];
    } else {
        for (size_t k = 0; k < nk; ++k) {
            k_los[k] = p_.dense_agg_key_ranges[k].first;
            k_spans[k] = static_cast<uint64_t>(p_.dense_agg_key_ranges[k].second) - static_cast<uint64_t>(p_.dense_agg_key_ranges[k].first) + 1ULL;
        }
        for (int k = static_cast<int>(nk) - 2; k >= 0; --k) {
            k_strides[static_cast<size_t>(k)] = k_strides[static_cast<size_t>(k + 1)] * k_spans[static_cast<size_t>(k + 1)];
        }
        span = k_strides[0] * k_spans[0];
    }
    bool has_cd = agg_needs_finalize();
    bool all_agg_bl = true;
    bool all_keys_bl = true;
    for (size_t k = 0; k < nk; ++k) {
        if (!is_branchless_safe(std::get<1>(p_.group_keys[k]))) all_keys_bl = false;
    }
    for (const auto& a : p_.aggregates) {
        if (a.distinct || a.func == "CPP_UDAF" || a.func == "ARRAY_AGG" || a.func == "JSONB_AGG" ||
            a.filter != nullptr || !a.order_by.empty()) all_agg_bl = false;
        if (a.arg && !is_branchless_safe(a.arg)) all_agg_bl = false;
    }
    auto count_and_d = [](auto&& self, const ExprIRPtr& e) -> int {
        if (!e) return 0;
        if (e->kind == ExprIR::Kind::Binary && e->op == "AND") return self(self, e->left) + self(self, e->right);
        return 1;
    };
    bool use_sink = p_.joins.empty() && !p_.post_join_filter && !p_.has_unnest && !uses_nested_ &&
                    p_.probe_filter && is_branchless_safe(p_.probe_filter) &&
                    p_.probe_table->tombstone_file.empty() &&
                    all_keys_bl && span <= 8192 && !has_cd && all_agg_bl &&
                    probe_stream_lz4_cols_.empty() && count_and_d(count_and_d, p_.probe_filter) < 3;
    uint64_t alloc_span = use_sink ? (span + 1) : span;

    bool use_shared_atomic_i64 = (span >= 16384 && !has_cd && p_.joins.empty() && p_.aggregates.size() == 1 &&
                                  p_.aggregates[0].func == "SUM" && p_.aggregates[0].filter == nullptr && !p_.aggregates[0].distinct &&
                                  p_.aggregates[0].arg && !p_.aggregates[0].arg->nullable &&
                                  is_scaled_i128_agg(0) && scaled_agg_fits_i64_[0] != 0 &&
                                  p_.fd_tracked_slots.empty());

    out_ << "    constexpr size_t kDenseSpan = " << span << "ULL;\n";
    for (size_t k = 0; k < nk; ++k) {
        out_ << "    constexpr int64_t kDenseLo_" << k << " = " << cpp_i64_lit(k_los[k]) << ";\n";
        out_ << "    constexpr uint64_t kDenseSpan_" << k << " = " << k_spans[k] << "ULL;\n";
        if (nk > 1 && k_strides[k] > 1) out_ << "    constexpr size_t kDenseStride_" << k << " = " << k_strides[k] << "ULL;\n";
    }
    auto emit_slot_checked = [&](std::vector<std::string>& stmts, bool branchless) -> std::pair<std::string, std::string> {
        std::string expr, in_rng;
        for (size_t k = 0; k < nk; ++k) {
            const auto& gir = std::get<1>(p_.group_keys[k]);
            auto [kv, kok] = emit_expr(gir, stmts, "i", "st", "gk", "wr", nullptr, branchless);
            std::string dk = fresh("dk");
            stmts.push_back("const uint64_t " + dk + " = static_cast<uint64_t>(static_cast<int64_t>(" + kv + ")) - static_cast<uint64_t>(kDenseLo_" + std::to_string(k) + ");");
            std::string chk = "(" + dk + " < kDenseSpan_" + std::to_string(k) + ")";
            if (kok != "true") chk = "((" + kok + ") && " + chk + ")";
            if (!in_rng.empty()) in_rng += " && ";
            in_rng += chk;
            std::string term = "static_cast<size_t>(" + dk + ")";
            if (nk > 1 && k_strides[k] > 1) term = "(" + term + " * kDenseStride_" + std::to_string(k) + ")";
            if (k > 0) expr += " + ";
            expr += term;
        }
        return {expr, in_rng};
    };
    auto emit_unpack_gk = [&](const std::string& ind) {
        out_ << ind << "GroupKey gk{};\n";
        if (nk == 1) {
            const auto& g0 = std::get<1>(p_.group_keys[0]);
            out_ << ind << "gk.k0 = static_cast<" << cpp_type_name(g0->dtype) << ">(static_cast<int64_t>(static_cast<uint64_t>(kDenseLo_0) + static_cast<uint64_t>(s)));\n";
        } else {
            out_ << ind << "size_t _rem = s;\n";
            for (size_t k = 0; k < nk; ++k) {
                const auto& gk_ir = std::get<1>(p_.group_keys[k]);
                if (k_strides[k] > 1) {
                    out_ << ind << "gk.k" << k << " = static_cast<" << cpp_type_name(gk_ir->dtype)
                         << ">(static_cast<int64_t>(static_cast<uint64_t>(kDenseLo_" << k << ") + static_cast<uint64_t>(_rem / kDenseStride_" << k << "))); _rem %= kDenseStride_" << k << ";\n";
                } else {
                    out_ << ind << "gk.k" << k << " = static_cast<" << cpp_type_name(gk_ir->dtype)
                         << ">(static_cast<int64_t>(static_cast<uint64_t>(kDenseLo_" << k << ") + static_cast<uint64_t>(_rem)));\n";
                }
            }
        }
    };

    int64_t dense_topk = (!p_.order_by.empty() && p_.limit.has_value() && (*p_.limit + p_.offset) > 0 &&
                          (*p_.limit + p_.offset) <= 4096 && !p_.distinct && p_.distinct_on_cols.empty())
                             ? (*p_.limit + p_.offset)
                             : 0;
    if (use_shared_atomic_i64) {
        // Shared L2/L3-resident atomic int64_t accumulator + 1-bit seen bitset:
        // shrinks 100K-slot working set by >80x vs per-thread __int128 tables and eliminates T-way merge.
        out_ << "    constexpr size_t kSeenWords = (kDenseSpan + 63ULL) / 64ULL;\n";
        if (opts_.emit_jit_entry) {
            out_ << "    bool sh_oom = false;\n"
                 << "    WarpVec<WarpAtomic<int64_t>> sh_sum_fb;\n"
                 << "    WarpVec<WarpAtomic<uint64_t>> sh_seen_fb;\n"
                 << "    WarpAtomic<int64_t>* __restrict sh_sum = static_cast<WarpAtomic<int64_t>*>(warpdb_host_scratch_calloc(ctx->out_handle, 0U, kDenseSpan * sizeof(WarpAtomic<int64_t>), 64ULL));\n"
                 << "    if (!sh_sum) [[unlikely]] {\n"
                 << "        if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); sh_oom = true; }\n"
                 << "        else { sh_sum_fb.resize(kDenseSpan); sh_sum = sh_sum_fb.data(); }\n"
                 << "    }\n"
                 << "    WarpAtomic<uint64_t>* __restrict sh_seen = sh_oom ? nullptr : static_cast<WarpAtomic<uint64_t>*>(warpdb_host_scratch_calloc(ctx->out_handle, 0U, kSeenWords * sizeof(WarpAtomic<uint64_t>), 64ULL));\n"
                 << "    if (!sh_oom && !sh_seen) [[unlikely]] {\n"
                 << "        if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); sh_oom = true; }\n"
                 << "        else { sh_seen_fb.resize(kSeenWords); sh_seen = sh_seen_fb.data(); }\n"
                 << "    }\n";
        } else {
            out_ << "    constexpr bool sh_oom = false;\n"
                 << "    WarpVec<WarpAtomic<int64_t>> sh_sum(kDenseSpan);\n"
                 << "    WarpVec<WarpAtomic<uint64_t>> sh_seen(kSeenWords);\n";
        }
        out_ << "    WarpAtomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        (void)tid;\n"
             << "        if (sh_oom || warp_has_io_error()) return;\n";
        emit_hoist_worker_ptrs("        ", true);
        emit_probe_lz4_decls("        ");
        std::vector<std::string> body, ks;
        auto [raw_slot, in_rng] = emit_slot_checked(ks, false);
        for (const auto& s : ks) body.push_back(s);
        body.push_back("if (!(" + in_rng + ")) continue;");
        body.push_back("size_t _slot = " + raw_slot + ";");
        std::string sv = emit_scaled_i128_expr(p_.aggregates[0].arg, scaled_agg_scale_[0], body, "i", false);
        body.push_back("sh_sum[_slot].fetch_add(static_cast<int64_t>(" + sv + "), WARP_MO_RELAXED);");
        body.push_back("uint64_t _sbit = 1ULL << (_slot & 63ULL);");
        body.push_back("if ((sh_seen[_slot >> 6].load(WARP_MO_RELAXED) & _sbit) == 0ULL) sh_seen[_slot >> 6].fetch_or(_sbit, WARP_MO_RELAXED);");
        emit_morsel_scan(body, false);
        out_ << "    };\n";
        emit_thread_launch();
        out_ << "    unsigned mt = static_cast<unsigned>(warp_max<size_t>(1ULL, warp_min<size_t>(nthreads, (kDenseSpan + 4095ULL) / 4096ULL)));\n"
             << "    WarpVec<WarpVec<OutputRow>> m_rows(mt);\n"
             << "    auto m_worker = [&](unsigned tid) {\n"
             << "        if (sh_oom || warp_has_io_error()) return;\n";
        emit_hoist_worker_ptrs("        ", false);
        out_ << "        size_t wlo = (kSeenWords * tid) / mt;\n"
             << "        size_t whi = (kSeenWords * (tid + 1)) / mt;\n"
             << "        auto& rows = m_rows[tid];\n";
        if (dense_topk > 0) out_ << "        rows.reserve(" << dense_topk << "ULL); OutputRowLess _tk_cmp{};\n";
        out_ << "        for (size_t w = wlo; w < whi; ++w) {\n"
             << "            uint64_t bits = sh_seen[w].load(WARP_MO_RELAXED);\n"
             << "            while (bits) {\n"
             << "                unsigned b = static_cast<unsigned>(__builtin_ctzll(bits));\n"
             << "                bits &= (bits - 1ULL);\n"
             << "                size_t s = (w << 6) | b;\n"
             << "                if (s >= kDenseSpan) break;\n"
             << "                AggState st{};\n"
             << "                st.a0 = static_cast<__int128>(sh_sum[s].load(WARP_MO_RELAXED));\n";
        if (!agg_elides_has(0)) out_ << "                st.a0_has = 1;\n";
        emit_unpack_gk("                ");
        emit_group_entry_to_row("                ", dense_topk);
        out_ << "            }\n        }\n    };\n"
             << "    warp_parallel(mt, m_worker);\n"
             << "    size_t total_out = 0; for (auto& v : m_rows) total_out += v.size();\n"
             << "    WarpVec<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& v : m_rows) rows.insert(rows.end(), v.begin(), v.end());\n";
        return;
    }

    // Per-morsel L1-resident int64_t accumulator array for small dense GROUP BY (e.g. TPC-H Q01: span = 6)
    bool use_morsel_i64_dense = (span <= 64 && !has_cd && p_.fd_tracked_slots.empty() &&
                                 !has_late_build_inverted() && !p_.witness.enabled &&
                                 !is_inverted_semi() && !use_grace_spill_join() && !has_full_or_right_join());
    if (use_morsel_i64_dense) {
        bool any_mi64 = false;
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.filter != nullptr || (a.func != "COUNT_STAR" && a.func != "COUNT" && a.func != "SUM" && a.func != "AVG")) {
                use_morsel_i64_dense = false;
                break;
            }
            if ((a.func == "SUM" || a.func == "AVG") && agg_has_own_sum(ai)) {
                if (is_scaled_i128_agg(ai)) {
                    if (is_scaled_morsel_i64_agg(ai)) any_mi64 = true;
                    else { use_morsel_i64_dense = false; break; }
                } else if (a.arg && is_decimal(a.arg->dtype)) {
                    use_morsel_i64_dense = false;
                    break;
                }
            }
        }
        if (!any_mi64) use_morsel_i64_dense = false;
    }

    const bool use_scratch_dense = (opts_.emit_jit_entry && agg_is_all_zero_init());
    out_ << "    WarpVec<WarpVec<AggState>> d_aggs(nthreads);\n"
         << "    WarpVec<WarpVec<uint8_t>> d_seen(nthreads);\n"
         << "    WarpVec<AggState*> d_aggs_p(nthreads, nullptr);\n"
         << "    WarpVec<uint8_t*> d_seen_p(nthreads, nullptr);\n"
         << "    WarpAtomic<size_t> next_rg{0};\n"
         << "    auto worker = [&](unsigned tid) {\n";
    if (use_scratch_dense) {
        out_ << "        AggState* __restrict my_a = static_cast<AggState*>(warpdb_host_scratch_calloc(ctx->out_handle, tid, " << alloc_span << "ULL * sizeof(AggState), 64ULL));\n"
             << "        if (!my_a) [[unlikely]] {\n"
             << "            if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); return; }\n"
             << "            d_aggs[tid].resize(" << alloc_span << "ULL); my_a = d_aggs[tid].data();\n"
             << "        }\n"
             << "        uint8_t* __restrict my_s = static_cast<uint8_t*>(warpdb_host_scratch_calloc(ctx->out_handle, tid, " << alloc_span << "ULL, 64ULL));\n"
             << "        if (!my_s) [[unlikely]] {\n"
             << "            if (ctx->memory_limit_bytes > 0) { warp_report_io_error(\"warpdb: memory_limit exceeded\"); return; }\n"
             << "            d_seen[tid].assign(" << alloc_span << "ULL, uint8_t(0)); my_s = d_seen[tid].data();\n"
             << "        }\n"
             << "        d_aggs_p[tid] = my_a; d_seen_p[tid] = my_s;\n";
    } else {
        out_ << "        d_aggs[tid].resize(" << alloc_span << "ULL);\n"
             << "        d_seen[tid].assign(" << alloc_span << "ULL, uint8_t(0));\n"
             << "        AggState* __restrict my_a = d_aggs[tid].data();\n"
             << "        uint8_t* __restrict my_s = d_seen[tid].data();\n"
             << "        d_aggs_p[tid] = my_a; d_seen_p[tid] = my_s;\n";
    }
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    if (use_morsel_i64_dense) {
        out_ << "        struct MorselDense {\n"
             << "            uint8_t seen = 0;\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                if (agg_has_own_cnt(ai)) out_ << "            int64_t a" << ai << " = 0;\n";
            } else if (a.func == "SUM") {
                if (!agg_has_own_sum(ai)) continue;
                std::string sct = is_scaled_morsel_i64_agg(ai) ? "int64_t" : cpp_type_name(a.dtype);
                out_ << "            " << sct << " a" << ai << " = 0;\n";
                if (!agg_elides_has(ai)) out_ << "            int32_t a" << ai << "_has = 0;\n";
            } else if (a.func == "AVG") {
                if (agg_has_own_sum(ai)) {
                    out_ << "            " << (is_scaled_morsel_i64_agg(ai) ? "int64_t a" : "double a") << ai << (is_scaled_morsel_i64_agg(ai) ? "_isum = 0;\n" : "_sum = 0.0;\n");
                }
                if (agg_has_own_cnt(ai)) out_ << "            int64_t a" << ai << "_cnt = 0;\n";
            }
        }
        out_ << "        };\n";
        auto emit_morsel_dense_updates = [&](std::vector<std::string>& stmts, const std::string& ind_u) {
            std::unordered_map<std::string, std::string> sc_cse;
            std::unordered_map<std::string, std::pair<std::string, std::string>> row_cse;
            for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                const auto& a = p_.aggregates[ai];
                std::string aid = std::to_string(ai);
                if (a.func == "COUNT_STAR") {
                    if (agg_has_own_cnt(ai)) stmts.push_back(ind_u + "mst.a" + aid + " += 1;");
                } else if (a.func == "COUNT") {
                    if (!agg_has_own_cnt(ai)) continue;
                    std::vector<std::string> sub;
                    auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", &row_cse);
                    (void)av;
                    for (const auto& s : sub) stmts.push_back(ind_u + s);
                    if (aok == "true") stmts.push_back(ind_u + "mst.a" + aid + " += 1;");
                    else stmts.push_back(ind_u + "if (" + aok + ") mst.a" + aid + " += 1;");
                } else if (a.func == "SUM") {
                    if (!agg_has_own_sum(ai)) continue;
                    if (is_scaled_morsel_i64_agg(ai)) {
                        std::vector<std::string> sub;
                        std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], sub, "i", false, &sc_cse);
                        for (const auto& s : sub) stmts.push_back(ind_u + s);
                        stmts.push_back(ind_u + "mst.a" + aid + " += (" + av + ");");
                        if (!agg_elides_has(ai)) stmts.push_back(ind_u + "mst.a" + aid + "_has = 1;");
                    } else {
                        std::vector<std::string> sub;
                        auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", &row_cse);
                        for (const auto& s : sub) stmts.push_back(ind_u + s);
                        std::string upd = "mst.a" + aid + " += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ");" +
                                          (agg_elides_has(ai) ? "" : (" mst.a" + aid + "_has = 1;"));
                        if (aok == "true") stmts.push_back(ind_u + upd);
                        else stmts.push_back(ind_u + "if (" + aok + ") { " + upd + " }");
                    }
                } else if (a.func == "AVG") {
                    if (!agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
                    if (is_scaled_morsel_i64_agg(ai)) {
                        if (agg_has_own_sum(ai)) {
                            std::vector<std::string> sub;
                            std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], sub, "i", false, &sc_cse);
                            for (const auto& s : sub) stmts.push_back(ind_u + s);
                            stmts.push_back(ind_u + "mst.a" + aid + "_isum += (" + av + ");");
                        }
                        if (agg_has_own_cnt(ai)) stmts.push_back(ind_u + "mst.a" + aid + "_cnt += 1;");
                    } else {
                        std::vector<std::string> sub;
                        auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", &row_cse);
                        for (const auto& s : sub) stmts.push_back(ind_u + s);
                        std::string upd;
                        if (agg_has_own_sum(ai)) upd += "mst.a" + aid + "_sum += double(" + av + "); ";
                        if (agg_has_own_cnt(ai)) upd += "mst.a" + aid + "_cnt += 1;";
                        if (aok == "true") stmts.push_back(ind_u + upd);
                        else stmts.push_back(ind_u + "if (" + aok + ") { " + upd + " }");
                    }
                }
            }
        };
        std::vector<std::string> m_flush_lines;
        m_flush_lines.push_back("for (size_t _ms = 0; _ms < kDenseSpan; ++_ms) {");
        m_flush_lines.push_back("    if (!ma[_ms].seen) continue;");
        m_flush_lines.push_back("    my_s[_ms] = 1;");
        m_flush_lines.push_back("    AggState& dst = my_a[_ms]; const MorselDense& src = ma[_ms];");
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai);
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                if (agg_has_own_cnt(ai)) m_flush_lines.push_back("    dst.a" + aid + " += src.a" + aid + ";");
            } else if (a.func == "SUM") {
                if (!agg_has_own_sum(ai)) continue;
                if (is_scaled_morsel_i64_agg(ai)) {
                    if (agg_elides_has(ai)) m_flush_lines.push_back("    dst.a" + aid + " += static_cast<__int128>(src.a" + aid + ");");
                    else m_flush_lines.push_back("    if (src.a" + aid + "_has) { dst.a" + aid + " += static_cast<__int128>(src.a" + aid + "); dst.a" + aid + "_has = 1; }");
                } else {
                    if (agg_elides_has(ai)) m_flush_lines.push_back("    dst.a" + aid + " += src.a" + aid + ";");
                    else m_flush_lines.push_back("    if (src.a" + aid + "_has) { dst.a" + aid + " += src.a" + aid + "; dst.a" + aid + "_has = 1; }");
                }
            } else if (a.func == "AVG") {
                if (agg_has_own_sum(ai)) {
                    if (is_scaled_morsel_i64_agg(ai)) m_flush_lines.push_back("    dst.a" + aid + "_isum += static_cast<__int128>(src.a" + aid + "_isum);");
                    else m_flush_lines.push_back("    dst.a" + aid + "_sum += src.a" + aid + "_sum;");
                }
                if (agg_has_own_cnt(ai)) m_flush_lines.push_back("    dst.a" + aid + "_cnt += src.a" + aid + "_cnt;");
            }
        }
        m_flush_lines.push_back("}");

        if (use_sink) {
            out_ << "        for (;;) {\n";
            emit_morsel_bounds("            ", false);
            out_ << "            MorselDense ma[" << alloc_span << "ULL]{};\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
            std::vector<std::string> pfs, ks, agb;
            auto [pv, _1] = emit_expr(p_.probe_filter, pfs, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pfs) out_ << "                " << s << "\n";
            auto [raw_slot, in_rng] = emit_slot_checked(ks, true);
            for (const auto& s : ks) out_ << "                " << s << "\n";
            out_ << "                size_t _slot = ((" << pv << ") && (" << in_rng << ")) ? (" << raw_slot << ") : kDenseSpan;\n"
                 << "                MorselDense& mst = ma[_slot];\n"
                 << "                mst.seen = 1;\n";
            emit_morsel_dense_updates(agb, "                ");
            for (const auto& s : agb) out_ << s << "\n";
            out_ << "            }\n";
            for (const auto& s : m_flush_lines) out_ << "            " << s << "\n";
            out_ << "        }\n    };\n";
        } else {
            std::vector<std::string> body, ks;
            auto [raw_slot, in_rng] = emit_slot_checked(ks, false);
            for (const auto& s : ks) body.push_back(s);
            body.push_back("if (!(" + in_rng + ")) continue;");
            body.push_back("size_t _slot = " + raw_slot + ";");
            body.push_back("MorselDense& mst = ma[_slot];");
            body.push_back("mst.seen = 1;");
            emit_morsel_dense_updates(body, "");
            std::vector<std::string> m_init = {"MorselDense ma[" + std::to_string(alloc_span) + "ULL]{};"};
            emit_morsel_scan(body, false, m_init, m_flush_lines);
            out_ << "    };\n";
        }
    } else if (use_sink) {
        out_ << "        for (;;) {\n";
        emit_morsel_bounds("            ", false);
        out_ << "            for (int64_t i = lo; i < hi; ++i) {\n";
        std::vector<std::string> pfs, ks, agb;
        auto [pv, _1] = emit_expr(p_.probe_filter, pfs, "i", "st", "gk", "wr", nullptr, true);
        for (const auto& s : pfs) out_ << "                " << s << "\n";
        auto [raw_slot, in_rng] = emit_slot_checked(ks, true);
        for (const auto& s : ks) out_ << "                " << s << "\n";
        out_ << "                size_t _slot = ((" << pv << ") && (" << in_rng << ")) ? (" << raw_slot << ") : kDenseSpan;\n"
             << "                my_s[_slot] = 1;\n"
             << "                AggState& st = my_a[_slot];\n";
        emit_agg_update_lines(agb, "st", "                ");
        for (const auto& s : agb) out_ << s << "\n";
        out_ << "            }\n        }\n    };\n";
    } else {
        std::vector<std::string> outer_hoist;
        if (has_late_build_inverted()) {
            collect_outer_hoists(p_.joins.back().table_slot, outer_hoist, hoisted_exprs_);
        }
        std::vector<std::string> body, ks;
        auto [raw_slot, in_rng] = emit_slot_checked(ks, false);
        for (const auto& s : ks) body.push_back(s);
        body.push_back("if (!(" + in_rng + ")) continue;");
        body.push_back("size_t _slot = " + raw_slot + ";");
        body.push_back("my_s[_slot] = 1;");
        body.push_back("AggState& st = my_a[_slot];");
        emit_agg_update_lines(body, "st", "");
        hoisted_exprs_.clear();
        emit_morsel_scan(body, false, {}, {}, outer_hoist);
        out_ << "    };\n";
    }
    emit_thread_launch();
    if (has_full_or_right_join()) {
        out_ << "    if (!warp_has_io_error() && d_aggs_p[0] && d_seen_p[0]) { AggState* __restrict my_a = d_aggs_p[0]; uint8_t* __restrict my_s = d_seen_p[0];\n";
        std::vector<std::string> obody, oks;
        auto [raw_slot, in_rng] = emit_slot_checked(oks, false);
        for (const auto& s : oks) obody.push_back(s);
        obody.push_back("if (!(" + in_rng + ")) continue;");
        obody.push_back("size_t _slot = " + raw_slot + ";");
        obody.push_back("my_s[_slot] = 1;");
        obody.push_back("AggState& st = my_a[_slot];");
        emit_agg_update_lines(obody, "st", "");
        emit_unmatched_outer_joins(obody, "    ");
        out_ << "    }\n";
    }

    if (span >= 4096) {
        out_ << "    unsigned mt = static_cast<unsigned>(warp_max<size_t>(1ULL, warp_min<size_t>(nthreads, (kDenseSpan + 4095ULL) / 4096ULL)));\n"
             << "    WarpVec<WarpVec<OutputRow>> m_rows(mt);\n"
             << "    auto m_worker = [&](unsigned tid) {\n"
             << "        const int32_t* _err_p = warp_runtime_error_ptr();\n"
             << "        if (_err_p && __atomic_load_n(_err_p, __ATOMIC_ACQUIRE) != 0) return;\n";
        emit_hoist_worker_ptrs("        ", false);
        out_ << "        size_t slo = (kDenseSpan * tid) / mt;\n"
             << "        size_t shi = (kDenseSpan * (tid + 1)) / mt;\n"
             << "        auto& rows = m_rows[tid];\n";
        if (dense_topk > 0) out_ << "        rows.reserve(" << dense_topk << "ULL); OutputRowLess _tk_cmp{};\n";
        out_ << "        for (size_t s = slo; s < shi; ++s) {\n"
             << "            if (((s & 4095ULL) == 0ULL) && _err_p && __atomic_load_n(_err_p, __ATOMIC_RELAXED) != 0) [[unlikely]] break;\n"
             << "            uint8_t any = 0; AggState st{};\n"
             << "            for (unsigned t = 0; t < nthreads; ++t) if (d_seen_p[t] && d_seen_p[t][s]) { st.merge(d_aggs_p[t][s]); any = 1; }\n"
             << "            if (!any) continue;\n";
        if (has_cd) out_ << "            st.finalize();\n";
        emit_unpack_gk("            ");
        emit_group_entry_to_row("            ", dense_topk);
        out_ << "        }\n    };\n"
             << "    warp_parallel(mt, m_worker);\n"
             << "    size_t total_out = 0; for (auto& v : m_rows) total_out += v.size();\n"
             << "    WarpVec<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& v : m_rows) rows.insert(rows.end(), v.begin(), v.end());\n";
    } else {
        out_ << "    WarpVec<OutputRow> rows; rows.reserve(kDenseSpan);\n"
             << "    const int32_t* _err_p = warp_runtime_error_ptr();\n"
             << "    if (!_err_p || __atomic_load_n(_err_p, __ATOMIC_ACQUIRE) == 0) {\n"
             << "        for (size_t s = 0; s < kDenseSpan; ++s) {\n"
             << "            if (((s & 1023ULL) == 0ULL) && _err_p && __atomic_load_n(_err_p, __ATOMIC_RELAXED) != 0) [[unlikely]] break;\n"
             << "            uint8_t any = 0; AggState st{};\n"
             << "            for (unsigned t = 0; t < nthreads; ++t) if (d_seen_p[t] && d_seen_p[t][s]) { st.merge(d_aggs_p[t][s]); any = 1; }\n"
             << "            if (!any) continue;\n";
        if (has_cd) out_ << "            st.finalize();\n";
        emit_unpack_gk("            ");
        emit_group_entry_to_row("            ");
        out_ << "        }\n    }\n";
    }
}

void Codegen::emit_group_key_extract(std::vector<std::string>& stmts) {
    stmts.push_back("GroupKey gk{};");
    for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
        const auto& g = std::get<1>(p_.group_keys[ki]);
        auto [kv, kok] = emit_expr(g, stmts);
        std::string cv = (g->dtype == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(g->dtype)) + ">(" + kv + ")");
        std::string zv = cpp_zero_val(g->dtype);
        if (g->nullable) {
            stmts.push_back("gk.kv" + std::to_string(ki) + " = (" + kok + ") ? 1 : 0;");
            stmts.push_back("gk.k" + std::to_string(ki) + " = gk.kv" + std::to_string(ki) + " ? " + cv + " : " + zv + ";");
        } else {
            stmts.push_back("gk.k" + std::to_string(ki) + " = " + cv + ";");
        }
    }
}

void Codegen::emit_thread_local_group_agg() {
    bool has_cd = agg_needs_finalize();
    int64_t init_cap = std::max<int64_t>(256, std::min<int64_t>(32768, p_.est_groups * 2));
    out_ << "    WarpVec<FlatGroupMap> maps; maps.reserve(nthreads);\n"
         << "    for (unsigned t = 0; t < nthreads; ++t) maps.emplace_back(" << init_cap << ");\n"
         << "    WarpAtomic<size_t> next_rg{0};\n"
         << "    auto worker = [&](unsigned tid) {\n"
         << "        FlatGroupMap& gm = maps[tid];\n";
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    std::vector<std::string> outer_hoist;
    if (has_late_build_inverted()) {
        collect_outer_hoists(p_.joins.back().table_slot, outer_hoist, hoisted_exprs_);
    }
    std::vector<std::string> body;
    emit_group_key_extract(body);
    body.push_back("uint64_t gh = hash_group_key(gk);");
    body.push_back("AggState& st = gm.get_or_insert(gk, gh);");
    emit_agg_update_lines(body, "st", "");
    hoisted_exprs_.clear();
    emit_morsel_scan(body, false, {}, {}, outer_hoist);
    out_ << "    };\n";
    emit_thread_launch();

    // Parallel tree merge across thread-local FlatGroupMaps (O(log T) steps instead of serial T-1 merges)
    out_ << "    for (unsigned step = 1; step < nthreads; step <<= 1) {\n"
         << "        unsigned npairs = (nthreads + (step << 1) - 1) / (step << 1);\n"
         << "        auto m_fn = [&](unsigned pi) {\n"
         << "            unsigned dst = pi * (step << 1);\n"
         << "            unsigned src = dst + step;\n"
         << "            if (src >= nthreads) return;\n"
         << "            FlatGroupMap& dm = maps[dst];\n"
         << "            for (size_t _si = 0; _si < maps[src].cur_cap; ++_si) {\n"
         << "                auto& e = maps[src].slots[_si];\n"
         << "                if (!e.hash) continue;\n"
         << "                dm.get_or_insert(e.key, e.hash).merge(e.val);\n"
         << "            }\n"
         << (uses_spill_ ? "            WarpVec<FlatGroupMap::Entry>().swap(maps[src].slots);\n"
                         : "            maps[src].slots.clear();\n")
         << "        };\n"
         << "        warp_parallel(npairs, m_fn);\n"
         << "    }\n"
         << "    FlatGroupMap& merged = maps[0];\n";
    if (has_full_or_right_join()) {
        out_ << "    { FlatGroupMap& gm = merged;\n";
        emit_unmatched_outer_joins(body, "    ");
        out_ << "    }\n";
    }
    if (has_cd) {
        out_ << "    if (merged.count >= 128 && nthreads > 1) {\n"
             << "        auto fin_fn = [&](unsigned tid) {\n"
             << "            size_t slo = (merged.cur_cap * tid) / nthreads;\n"
             << "            size_t shi = (merged.cur_cap * (tid + 1)) / nthreads;\n"
             << "            for (size_t _si = slo; _si < shi; ++_si) {\n"
             << "                auto& e = merged.slots[_si];\n"
             << "                if (e.hash) e.val.finalize();\n"
             << "            }\n"
             << "        };\n"
             << "        warp_parallel(nthreads, fin_fn);\n"
             << "    } else {\n"
             << "        for (size_t _si = 0; _si < merged.cur_cap; ++_si) {\n"
             << "            auto& e = merged.slots[_si];\n"
             << "            if (e.hash) e.val.finalize();\n"
             << "        }\n"
             << "    }\n";
    }
    out_ << "    WarpVec<OutputRow> rows; rows.reserve(merged.count);\n"
         << "    for (size_t _si = 0; _si < merged.cur_cap; ++_si) {\n"
         << "        auto& e = merged.slots[_si];\n"
         << "        if (!e.hash) continue;\n"
         << "        const GroupKey& gk = e.key; AggState& st = e.val;\n";
    emit_group_entry_to_row("        ");
    out_ << "    }\n";
}

void Codegen::emit_sorted_streaming_agg() {
    const auto& g0 = std::get<1>(p_.group_keys[0]);
    std::string kt = cpp_type_name(g0->dtype);
    out_ << "    struct StreamChunk {\n"
         << "        bool has_first = false, has_last = false;\n"
         << "        GroupKey first_k{}, last_k{};\n"
         << "        AggState first_st{}, last_st{};\n"
         << "        WarpVec<OutputRow> mid_rows;\n"
         << "    };\n"
         << "    WarpVec<StreamChunk> s_chunks(nthreads);\n"
         << "    auto worker = [&](unsigned tid) {\n"
         << "        size_t rg_lo = (active_rgs.size() * tid) / nthreads;\n"
         << "        size_t rg_hi = (active_rgs.size() * (tid + 1)) / nthreads;\n"
         << "        auto& ch = s_chunks[tid];\n"
         << "        auto& rows = ch.mid_rows;\n"
         << "        bool has_cur = false;\n"
         << "        GroupKey cur_gk{};\n"
         << "        AggState cur_st{};\n";
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    out_ << "        auto push_done = [&](GroupKey gk, AggState st) __attribute__((noinline)) {\n"
         << "            if (!ch.has_first) { ch.has_first = true; ch.first_k = gk; ch.first_st = st; return; }\n";
    bool has_fd_slot0 = false;
    for (int32_t fds : p_.fd_tracked_slots) {
        if (fds == 0) { has_fd_slot0 = true; out_ << "            [[maybe_unused]] int64_t i = st.fd_r_0;\n"; }
        else out_ << "            [[maybe_unused]] int64_t r_" << fds << " = st.fd_r_" << fds << ";\n";
    }
    const std::string r0_var = has_fd_slot0 ? "i" : "0";
    out_ << "            OutputRow row{};\n";
    for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
        auto lzit = lazy_out_col_.find(oi);
        if (lzit != lazy_out_col_.end()) {
            int32_t ls = lzit->second.first;
            std::string rv = (ls == 0) ? "i" : ("r_" + std::to_string(ls));
            out_ << "            row.c" << oi << " = static_cast<int32_t>(" << rv << ");\n";
            continue;
        }
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, r0_var, "st", "gk");
        for (const auto& s : os) out_ << "            " << s << "\n";
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        out_ << "            row.c" << oi << " = " << cv << ";\n";
        if (p_.outputs[oi].expr->nullable) out_ << "            row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
    }
    out_ << "            rows.push_back(row);\n"
         << "        };\n"
         << "        auto emit_done = [&](const GroupKey& gk, const AggState& st) {\n"
         << "            if (!ch.has_first) [[unlikely]] { push_done(gk, st); return; }\n";
    if (p_.having) {
        for (int32_t fds : p_.fd_tracked_slots) {
            if (fds == 0) out_ << "            [[maybe_unused]] int64_t i = st.fd_r_0;\n";
            else out_ << "            [[maybe_unused]] int64_t r_" << fds << " = st.fd_r_" << fds << ";\n";
        }
        std::vector<std::string> hs;
        auto [hv, hok] = emit_expr(p_.having, hs, r0_var, "st", "gk");
        for (const auto& s : hs) out_ << "            " << s << "\n";
        out_ << "            if (!((" << hok << ") && ((" << hv << ") != 0))) return;\n";
    }
    out_ << "            push_done(gk, st);\n"
         << "        };\n"
         << "        for (size_t pos = rg_lo; pos < rg_hi; ++pos) {\n"
         << "            int64_t lo = static_cast<int64_t>(_ar_p ? _ar_p[pos] : static_cast<int32_t>(pos)) * _rgsz;\n"
         << "            int64_t hi = warp_min(_tr0, lo + _rgsz);\n";
    emit_probe_lz4_decode("            ");
    if (p_.joins.empty()) {
        out_ << "            for (int64_t i = lo; i < hi; ++i) {\n";
        emit_tomb_skip(0, "i", "                ");
        if (p_.probe_filter) {
            std::vector<std::string> pf;
            auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "cur_st", "cur_gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
            for (const auto& s : pf) out_ << "                " << s << "\n";
            out_ << "                if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }
        {
            std::vector<std::string> ks;
            auto [kv, _] = emit_expr(g0, ks);
            for (const auto& s : ks) out_ << "                " << s << "\n";
            out_ << "                " << kt << " _k = static_cast<" << kt << ">(" << kv << ");\n"
                 << "                if (!has_cur) [[unlikely]] { has_cur = true; cur_gk.k0 = _k; cur_st = AggState{}; }\n"
                 << "                else if (!(" << eq_expr("_k", "cur_gk.k0", g0->dtype) << ")) { emit_done(cur_gk, cur_st); cur_gk.k0 = _k; cur_st = AggState{}; }\n";
            std::vector<std::string> agb;
            emit_agg_update_lines(agb, "cur_st", "                ");
            for (const auto& s : agb) out_ << s << "\n";
        }
        out_ << "            }\n        }\n";
    } else {
        std::vector<std::string> body;
        {
            auto [kv, _] = emit_expr(g0, body);
            body.push_back(kt + " _k = static_cast<" + kt + ">(" + kv + ");");
            body.push_back("if (!has_cur) [[unlikely]] { has_cur = true; cur_gk.k0 = _k; cur_st = AggState{}; }");
            body.push_back("else if (!(" + eq_expr("_k", "cur_gk.k0", g0->dtype) + ")) { emit_done(cur_gk, cur_st); cur_gk.k0 = _k; cur_st = AggState{}; }");
            emit_agg_update_lines(body, "cur_st", "");
        }
        if (can_use_prefetch_batch_probe()) {
            emit_prefetch_batch_rg_loop(body, "            ");
            out_ << "        }\n";
        } else {
            out_ << "            for (int64_t i = lo; i < hi; ++i) {\n";
            emit_probe_pipeline(body, "                ");
            out_ << "            }\n        }\n";
        }
    }
    out_ << "        if (has_cur) {\n"
         << "            if (!ch.has_first) { ch.has_first = true; ch.first_k = cur_gk; ch.first_st = cur_st; }\n"
         << "            else { ch.has_last = true; ch.last_k = cur_gk; ch.last_st = cur_st; }\n"
         << "        }\n    };\n";
    emit_thread_launch();
    out_ << "    size_t total_out = 0; for (const auto& ch : s_chunks) total_out += ch.mid_rows.size();\n"
         << "    WarpVec<OutputRow> rows; rows.reserve(total_out + static_cast<size_t>(nthreads) * 2ULL);\n"
         << "    bool has_b = false; GroupKey b_gk{}; AggState b_st{};\n"
         << "    auto flush_b = [&]() {\n"
         << "        if (!has_b) return;\n"
         << "        const GroupKey& gk = b_gk; const AggState& st = b_st;\n"
         << "        has_b = false;\n";
    for (int32_t fds : p_.fd_tracked_slots) {
        if (fds == 0) out_ << "        [[maybe_unused]] int64_t i = st.fd_r_0;\n";
        else out_ << "        [[maybe_unused]] int64_t r_" << fds << " = st.fd_r_" << fds << ";\n";
    }
    if (p_.having) {
        std::vector<std::string> hs;
        auto [hv, hok] = emit_expr(p_.having, hs, r0_var, "st", "gk");
        for (const auto& s : hs) out_ << "        " << s << "\n";
        out_ << "        if (!((" << hok << ") && ((" << hv << ") != 0))) return;\n";
    }
    out_ << "        OutputRow row{};\n";
    for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
        auto lzit = lazy_out_col_.find(oi);
        if (lzit != lazy_out_col_.end()) {
            int32_t ls = lzit->second.first;
            std::string rv = (ls == 0) ? "i" : ("r_" + std::to_string(ls));
            out_ << "        row.c" << oi << " = static_cast<int32_t>(" << rv << ");\n";
            continue;
        }
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, r0_var, "st", "gk");
        for (const auto& s : os) out_ << "        " << s << "\n";
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        out_ << "        row.c" << oi << " = " << cv << ";\n";
        if (p_.outputs[oi].expr->nullable) out_ << "        row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
    }
    out_ << "        rows.push_back(row);\n    };\n"
         << "    for (unsigned t = 0; t < nthreads; ++t) {\n"
         << "        auto& ch = s_chunks[t];\n"
         << "        if (ch.has_first) {\n"
         << "            if (has_b && " << eq_expr("b_gk.k0", "ch.first_k.k0", g0->dtype) << ") { b_st.merge(ch.first_st); }\n"
         << "            else { flush_b(); has_b = true; b_gk = ch.first_k; b_st = ch.first_st; }\n"
         << "        }\n"
         << "        if (!ch.mid_rows.empty()) {\n"
         << "            flush_b();\n"
         << "            rows.insert(rows.end(), ch.mid_rows.begin(), ch.mid_rows.end());\n"
         << "        }\n"
         << "        if (ch.has_last) {\n"
         << "            if (has_b && " << eq_expr("b_gk.k0", "ch.last_k.k0", g0->dtype) << ") { b_st.merge(ch.last_st); }\n"
         << "            else { flush_b(); has_b = true; b_gk = ch.last_k; b_st = ch.last_st; }\n"
         << "        }\n"
         << "    }\n"
         << "    flush_b();\n";
}

bool Codegen::radix_item_has_varlen() const {
    for (const auto& gk : p_.group_keys) {
        WarpType dt = std::get<1>(gk)->dtype;
        if (is_gs_backed(dt) || is_nested(dt)) return true;
    }
    for (const auto& a : p_.aggregates) {
        if (a.func == "STRING_AGG" || a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") return true;
        if (a.arg && (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype))) return true;
        if (a.arg2 && (is_gs_backed(a.arg2->dtype) || is_nested(a.arg2->dtype))) return true;
        for (const auto& ob : a.order_by) {
            if (ob.expr && (is_gs_backed(ob.expr->dtype) || ob.expr->dtype == WarpType::DICT_STRING || is_nested(ob.expr->dtype))) return true;
        }
        if (a.func == "CPP_UDAF") {
            for (const auto& ua : a.udaf_args) {
                if (ua && (is_gs_backed(ua->dtype) || is_nested(ua->dtype))) return true;
            }
        }
    }
    return false;
}

bool Codegen::can_spill_radix() const {
    if (p_.memory_limit_bytes == 0 || use_radix_rle() || p_.group_keys.empty() ||
        p_.dense_agg_range.has_value() || p_.use_sorted_streaming_agg ||
        has_full_or_right_join()) {
        return false;
    }
    return true;
}

bool Codegen::use_spillable_radix_agg() const {
    return (p_.use_radix_agg && !agg_needs_finalize()) || can_spill_radix();
}

void Codegen::emit_radix_group_agg() {
    bool rle = use_radix_rle();
    bool spill = can_spill_radix();
    bool varlen_ri = spill && radix_item_has_varlen();
    bool need_fin = agg_needs_finalize();
    auto is_dvec = [](const AggSpec& a) -> bool {
        return a.distinct && a.arg &&
               (a.func == "SUM" || a.func == "AVG" || a.func == "COUNT" ||
                a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" ||
                a.func == "VAR_SAMP" || a.func == "VAR_POP");
    };
    out_ << "    constexpr size_t kParts = 64;\n"
         << "    WarpVec<WarpVec<WarpVec<RadixItem>>> t_parts(nthreads);\n";
    if (spill) {
        out_ << "    std::string sp_paths[kParts];\n"
             << "    int sp_fds[kParts];\n"
             << "    int64_t sp_counts[kParts] = {};\n"
             << "    pthread_mutex_t sp_mtx[kParts];\n"
             << "    for (size_t p = 0; p < kParts; ++p) { sp_fds[p] = -1; ::pthread_mutex_init(&sp_mtx[p], nullptr); }\n"
             << "    long sp_pid = static_cast<long>(::getpid());\n"
             << "    uint64_t sp_seq = g_spill_seq.fetch_add(1, WARP_MO_RELAXED);\n"
             << "    size_t sp_thresh = warp_max<size_t>(16ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(nthreads) * kParts * (sizeof(RadixItem) + " << (varlen_ri ? "96ULL" : "0ULL") << ") + 1ULL));\n"
             << "    [[maybe_unused]] size_t sp_byte_thresh = warp_max<size_t>(32768ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(nthreads) + 1ULL));\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) { t_parts[t].resize(kParts); for (size_t p = 0; p < kParts; ++p) t_parts[t][p].reserve(warp_min<size_t>(sp_thresh, 256ULL)); }\n";
    } else {
        out_ << "    size_t res_p = (t_rows[0] >= 65536) ? warp_min<size_t>(" << (rle ? "4096ULL" : "8192ULL")
             << ", warp_max<size_t>(" << (rle ? "256ULL" : "512ULL") << ", static_cast<size_t>(t_rows[0]) / (static_cast<size_t>(nthreads) * "
             << (rle ? "256ULL" : "128ULL") << " + 1ULL))) : 0ULL;\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) { t_parts[t].resize(kParts); if (res_p) for (size_t p = 0; p < kParts; ++p) t_parts[t][p].reserve(res_p); }\n";
    }
    out_ << "    WarpAtomic<size_t> next_rg{0};\n"
         << "    auto worker = [&](unsigned tid) {\n"
         << "        auto& my_p = t_parts[tid];\n";
    if (varlen_ri) {
        out_ << "        size_t my_buf_bytes = 0;\n"
             << "        bool my_did_spill = false;\n"
             << "        auto flush_all_my_p = [&]() {\n"
             << "            for (size_t _fp = 0; _fp < kParts && !warp_has_io_error(); ++_fp) {\n"
             << "                if (my_p[_fp].empty()) continue;\n"
             << "                ::pthread_mutex_lock(&sp_mtx[_fp]);\n"
             << "                if (!warp_has_io_error()) {\n"
             << "                    if (sp_fds[_fp] < 0) { sp_fds[_fp] = warp_open_spill_file(\"agg\", sp_pid, sp_seq, _fp, sp_paths[_fp]); if (sp_fds[_fp] < 0) warp_report_io_error(\"warpdb: radix agg spill open error\"); }\n"
             << "                    if (sp_fds[_fp] >= 0) {\n"
             << "                        WarpSpillWriter _rsw(sp_fds[_fp]); bool _rwok = true;\n"
             << "                        for (const auto& _x : my_p[_fp]) { if (!radix_write_item(_rsw, _x)) { _rwok = false; break; } }\n"
             << "                        if (_rwok && !_rsw.flush()) _rwok = false;\n"
             << "                        if (_rwok) sp_counts[_fp] += static_cast<int64_t>(my_p[_fp].size());\n"
             << "                        else warp_report_io_error(\"warpdb: radix agg spill write error\");\n"
             << "                    }\n"
             << "                }\n"
             << "                ::pthread_mutex_unlock(&sp_mtx[_fp]);\n"
             << "                my_p[_fp].clear();\n"
             << "            }\n"
             << "            my_buf_bytes = 0;\n"
             << "            my_did_spill = true;\n"
             << (uses_gs_ ? "            warp_str_arena().reset();\n" : "")
             << "        };\n";
    }
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    if (rle) {
        out_ << "        bool has_rle = false;\n"
             << "        GroupKey rle_gk{};\n"
             << "        uint64_t rle_h = 0;\n"
             << "        AggState rle_st{};\n"
             << "        auto flush_rle = [&]() {\n"
             << "            if (has_rle) { my_p[rle_h >> 58].push_back({rle_h, rle_gk, rle_st}); has_rle = false; }\n"
             << "        };\n";
    }
    std::vector<std::string> outer_hoist;
    if (has_late_build_inverted()) {
        collect_outer_hoists(p_.joins.back().table_slot, outer_hoist, hoisted_exprs_);
    }
    std::vector<std::string> body;
    emit_group_key_extract(body);
    if (rle) {
        body.push_back("if (!has_rle || !(gk == rle_gk)) { flush_rle(); rle_gk = gk; rle_h = hash_group_key(gk); rle_st = AggState{}; has_rle = true; }");
        emit_agg_update_lines(body, "rle_st", "");
    } else {
        body.push_back("uint64_t gh = hash_group_key(gk);");
        body.push_back("RadixItem ri{}; ri.hash = gh; ri.key = gk;");
        std::unordered_map<std::string, std::string> r_sc_cse;
        std::unordered_map<std::string, std::pair<std::string, std::string>> r_row_cse;
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai);
            if (!is_dvec(a)) {
                if ((a.func == "COUNT_STAR" || a.func == "COUNT") && !agg_has_own_cnt(ai)) continue;
                if (a.func == "SUM" && !agg_has_own_sum(ai)) continue;
                if (a.func == "AVG" && !agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
            }
            std::string ind_r;
            if (a.filter) {
                auto [fv, fok] = emit_expr(a.filter, body);
                body.push_back("if ((" + fok + ") && ((" + fv + ") != 0)) {");
                ind_r = "    ";
            }
            if (a.func == "CPP_UDAF") {
                std::vector<std::string> sub;
                std::string all_ok = "true";
                for (size_t k = 0; k < a.udaf_args.size(); ++k) {
                    auto [uv, uok] = emit_expr(a.udaf_args[k], sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                    std::string ct = cpp_type_name(a.udaf->args[k].second);
                    std::string cv = (is_gs_backed(a.udaf->args[k].second) || is_nested(a.udaf->args[k].second)) ? uv : ("static_cast<" + ct + ">(" + uv + ")");
                    sub.push_back("ri.u" + aid + "_" + std::to_string(k) + " = " + cv + ";");
                    if (uok != "true") {
                        if (all_ok == "true") all_ok = "(" + uok + ")";
                        else all_ok += " && (" + uok + ")";
                    }
                }
                for (const auto& s : sub) body.push_back(ind_r + s);
                body.push_back(ind_r + "ri.uv" + aid + " = (" + all_ok + ") ? 1 : 0;");
                if (a.filter) body.push_back("}");
                continue;
            }
            if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
                std::vector<std::string> sub;
                auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                for (const auto& s : sub) body.push_back(ind_r + s);
                std::string dref;
                size_t dlen = 0;
                if (a.arg->dtype == WarpType::DICT_STRING) {
                    int32_t did = dict_id_for(a.arg);
                    if (did >= 0) { dref = "kColDictStr_" + std::to_string(did); dlen = dict_table_lens_[static_cast<size_t>(did)]; }
                }
                std::string wnv = emit_wrap_to_wn(av, aok, a.arg->dtype, dref, dlen, a.arg->decimal_scale);
                body.push_back(ind_r + "ri.v" + aid + " = " + wnv + "; ri.vv" + aid + " = 1;");
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    std::vector<std::string> osub;
                    auto [okv, okok] = emit_expr(a.order_by[ok_i].expr, osub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                    for (const auto& s : osub) body.push_back(ind_r + s);
                    std::string ocv = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING)
                        ? as_gs(a.order_by[ok_i].expr, okv)
                        : (is_gs_backed(a.order_by[ok_i].expr->dtype) || is_nested(a.order_by[ok_i].expr->dtype)
                               ? okv
                               : ("static_cast<" + std::string(cpp_type_name(a.order_by[ok_i].expr->dtype)) + ">(" + okv + ")"));
                    if (a.order_by[ok_i].expr->nullable) {
                        body.push_back(ind_r + "ri.okv" + aid + "_" + std::to_string(ok_i) + " = (" + okok + ") ? 1U : 0U;");
                        body.push_back(ind_r + "if (ri.okv" + aid + "_" + std::to_string(ok_i) + ") ri.ok" + aid + "_" + std::to_string(ok_i) + " = " + ocv + ";");
                    } else {
                        body.push_back(ind_r + "ri.ok" + aid + "_" + std::to_string(ok_i) + " = " + ocv + ";");
                    }
                }
                if (a.filter) body.push_back("}");
                continue;
            }
            if (a.func == "STRING_AGG") {
                std::vector<std::string> sub, sub2;
                auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                for (const auto& s : sub) body.push_back(ind_r + s);
                auto [sv, sok] = emit_expr(a.arg2, sub2, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                for (const auto& s : sub2) body.push_back(ind_r + s);
                std::string gval = as_gs(a.arg, av);
                body.push_back(ind_r + "if ((" + aok + ") && (" + sok + ")) {");
                body.push_back(ind_r + "    ri.v" + aid + " = " + gval + "; ri.s" + aid + " = " + sv + "; ri.vv" + aid + " = 1;");
                for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                    std::vector<std::string> osub;
                    auto [okv, okok] = emit_expr(a.order_by[ok_i].expr, osub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                    for (const auto& s : osub) body.push_back(ind_r + "    " + s);
                    std::string ocv = (a.order_by[ok_i].expr->dtype == WarpType::DICT_STRING)
                        ? as_gs(a.order_by[ok_i].expr, okv)
                        : (is_gs_backed(a.order_by[ok_i].expr->dtype) || is_nested(a.order_by[ok_i].expr->dtype)
                               ? okv
                               : ("static_cast<" + std::string(cpp_type_name(a.order_by[ok_i].expr->dtype)) + ">(" + okv + ")"));
                    if (a.order_by[ok_i].expr->nullable) {
                        body.push_back(ind_r + "    ri.okv" + aid + "_" + std::to_string(ok_i) + " = (" + okok + ") ? 1U : 0U;");
                        body.push_back(ind_r + "    if (ri.okv" + aid + "_" + std::to_string(ok_i) + ") ri.ok" + aid + "_" + std::to_string(ok_i) + " = " + ocv + ";");
                    } else {
                        body.push_back(ind_r + "    ri.ok" + aid + "_" + std::to_string(ok_i) + " = " + ocv + ";");
                    }
                }
                body.push_back(ind_r + "}");
                if (a.filter) body.push_back("}");
                continue;
            }
            if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
                std::vector<std::string> sub, sub2;
                auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                for (const auto& s : sub) body.push_back(ind_r + s);
                auto [ov, ook] = emit_expr(a.arg2, sub2, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                for (const auto& s : sub2) body.push_back(ind_r + s);
                std::string cv = (is_gs_backed(a.dtype) || is_nested(a.dtype)) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
                std::string co = (is_gs_backed(a.arg2->dtype) || is_nested(a.arg2->dtype)) ? ov : ("static_cast<" + std::string(cpp_type_name(a.arg2->dtype)) + ">(" + ov + ")");
                body.push_back(ind_r + "if ((" + aok + ") && (" + ook + ")) { ri.v" + aid + " = " + cv + "; ri.o" + aid + " = " + co + "; ri.vv" + aid + " = 1; }");
                if (a.filter) body.push_back("}");
                continue;
            }
            if (a.func == "COUNT_STAR") {
                if (a.filter) body.push_back(ind_r + "ri.vv" + aid + " = 1;");
                if (a.filter) body.push_back("}");
                continue;
            }
            if (!is_dvec(a) && a.func == "COUNT") {
                if (a.arg->nullable || a.filter != nullptr) {
                    if (a.arg && a.arg->kind == ExprIR::Kind::ColRef) {
                        std::string vc = emit_col_valid_only(a.arg, "i");
                        body.push_back(ind_r + "ri.vv" + aid + " = (" + vc + ") ? 1 : 0;");
                    } else {
                        std::vector<std::string> sub;
                        auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                        (void)av;
                        for (const auto& s : sub) body.push_back(ind_r + s);
                        body.push_back(ind_r + "ri.vv" + aid + " = (" + aok + ") ? 1 : 0;");
                    }
                }
                if (a.filter) body.push_back("}");
                continue;
            }
            if (!is_dvec(a) && a.func == "AVG" && !agg_has_own_sum(ai)) {
                if (a.arg->nullable || a.filter != nullptr) {
                    std::vector<std::string> sub;
                    auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
                    (void)av;
                    for (const auto& s : sub) body.push_back(ind_r + s);
                    body.push_back(ind_r + "ri.vv" + aid + " = (" + aok + ") ? 1 : 0;");
                }
                if (a.filter) body.push_back("}");
                continue;
            }
            if (!a.arg) {
                if (a.filter) {
                    body.push_back(ind_r + "ri.vv" + aid + " = 1;");
                    body.push_back("}");
                }
                continue;
            }
            if (!is_dvec(a) && is_scaled_i128_agg(ai)) {
                std::vector<std::string> sub;
                std::string av = emit_scaled_i128_expr(a.arg, scaled_agg_scale_[ai], sub, "i", scaled_agg_wide_[ai] != 0, a.filter ? nullptr : &r_sc_cse);
                for (const auto& s : sub) body.push_back(ind_r + s);
                bool fits64 = (ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0);
                body.push_back(ind_r + "ri.v" + aid + " = static_cast<" + std::string(fits64 ? "int64_t" : "__int128") + ">(" + av + ");");
                if (a.filter) body.push_back("}");
                continue;
            }
            std::vector<std::string> sub;
            auto [av, aok] = emit_expr(a.arg, sub, "i", "st", "gk", "wr", a.filter ? nullptr : &r_row_cse);
            for (const auto& s : sub) body.push_back(ind_r + s);
            std::string cv = (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) ? av : ("static_cast<" + std::string(cpp_type_name(a.arg->dtype)) + ">(" + av + ")");
            std::string zv = cpp_zero_val(a.arg->dtype);
            if (a.arg->nullable || a.filter != nullptr) {
                body.push_back(ind_r + "ri.vv" + aid + " = (" + aok + ") ? 1 : 0;");
                body.push_back(ind_r + "ri.v" + aid + " = ri.vv" + aid + " ? " + cv + " : " + zv + ";");
            } else {
                body.push_back(ind_r + "ri.v" + aid + " = " + cv + ";");
            }
            if (a.filter) body.push_back("}");
        }
        for (int32_t fds : p_.fd_tracked_slots) {
            std::string rv = (fds == 0) ? "i" : ("r_" + std::to_string(fds));
            body.push_back("ri.fd_r_" + std::to_string(fds) + " = static_cast<int32_t>(" + rv + ");");
        }
        body.push_back("my_p[gh >> 58].push_back(warp_move(ri));");
        if (spill) {
            if (varlen_ri) {
                std::string sz_expr = "sizeof(RadixItem) + 32ULL";
                for (size_t gi = 0; gi < p_.group_keys.size(); ++gi) {
                    if (is_gs_backed(std::get<1>(p_.group_keys[gi])->dtype))
                        sz_expr += " + static_cast<size_t>(my_p[_sp].back().key.k" + std::to_string(gi) + ".len)";
                }
                for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                    const auto& a = p_.aggregates[ai];
                    if (a.arg && is_gs_backed(a.arg->dtype) &&
                        (a.func == "MIN" || a.func == "MAX" || a.func == "FIRST" ||
                         a.func == "LAST" || a.func == "STRING_AGG")) {
                        sz_expr += " + static_cast<size_t>(my_p[_sp].back().v" + std::to_string(ai) + ".len)";
                    }
                }
                body.push_back("{ size_t _sp = static_cast<size_t>(gh >> 58); my_buf_bytes += (" + sz_expr + "); if (my_p[_sp].size() >= sp_thresh || my_buf_bytes >= sp_byte_thresh) flush_all_my_p(); }");
            } else {
                body.push_back("{ size_t _sp = static_cast<size_t>(gh >> 58); if (my_p[_sp].size() >= sp_thresh) { "
                               "::pthread_mutex_lock(&sp_mtx[_sp]); "
                               "if (!warp_has_io_error()) { "
                               "if (sp_fds[_sp] < 0) { sp_fds[_sp] = warp_open_spill_file(\"agg\", sp_pid, sp_seq, _sp, sp_paths[_sp]); if (sp_fds[_sp] < 0) warp_report_io_error(\"warpdb: radix agg spill open error\"); } "
                               "if (sp_fds[_sp] >= 0) { if (warp_spill_write_all(sp_fds[_sp], my_p[_sp].data(), my_p[_sp].size() * sizeof(RadixItem))) sp_counts[_sp] += static_cast<int64_t>(my_p[_sp].size()); else warp_report_io_error(\"warpdb: radix agg spill write error\"); } "
                               "} ::pthread_mutex_unlock(&sp_mtx[_sp]); my_p[_sp].clear(); } }");
            }
        }
    }
    hoisted_exprs_.clear();
    emit_morsel_scan(body, false, {}, {}, outer_hoist);
    if (varlen_ri) out_ << "        if (my_did_spill) flush_all_my_p();\n";
    out_ << (rle ? "        flush_rle();\n" : "") << "    };\n";
    emit_thread_launch();
    if (has_full_or_right_join()) {
        out_ << "    { auto& my_p = t_parts[0];\n";
        emit_unmatched_outer_joins(body, "    ");
        out_ << "    }\n";
    }
    if (spill) {
        out_ << "    for (size_t p = 0; p < kParts; ++p) { if (sp_fds[p] >= 0) { if (::close(sp_fds[p]) != 0) warp_report_io_error(\"warpdb: radix agg spill close error\"); sp_fds[p] = -1; } ::pthread_mutex_destroy(&sp_mtx[p]); }\n";
    }

    int64_t est_pp = std::max<int64_t>(256, (p_.est_groups / 64) * 2 + 256);
    out_ << "    WarpVec<WarpVec<OutputRow>> part_rows(kParts);\n"
         << "    WarpAtomic<size_t> next_p{0};\n";
    if (spill) {
        out_ << "    unsigned p_max_t = static_cast<unsigned>(warp_max<uint64_t>(1ULL, warp_min<uint64_t>(nthreads, g_mem_limit / (4ULL * 1024ULL * 1024ULL) + 1ULL)));\n"
             << "    size_t sp_rbuf_n = warp_max<size_t>(256ULL, warp_min<size_t>(16384ULL, (g_mem_limit / 16ULL) / (static_cast<size_t>(p_max_t) * sizeof(RadixItem) + 1ULL)));\n"
             << "    auto p_worker = [&](unsigned p_tid) {\n"
             << "        if (p_tid >= p_max_t) return;\n";
    } else {
        out_ << "    auto p_worker = [&](unsigned) {\n";
    }
    emit_hoist_worker_ptrs("        ", false);
    out_ << "        FlatGroupMap gm(64);\n"
         << "        for (;;) {\n"
         << "            if (WARP_CANCELLED()" << (spill ? " || warp_has_io_error()" : "") << ") break;\n"
         << "            size_t pid = next_p.fetch_add(1, WARP_MO_RELAXED);\n"
         << "            if (pid >= kParts) break;\n"
         << "            size_t p_cnt = 0;\n"
         << "            for (unsigned t = 0; t < nthreads; ++t) p_cnt += t_parts[t][pid].size();\n";
    if (spill) {
        out_ << "            bool has_sp = !sp_paths[pid].empty();\n"
             << "            if (p_cnt == 0 && !has_sp) continue;\n"
             << "            size_t p_cap = warp_max<size_t>(256ULL, warp_min<size_t>((p_cnt + (has_sp ? 8192ULL : 0ULL)) * 2ULL, " << est_pp << "ULL));\n";
    } else {
        out_ << "            if (p_cnt == 0) continue;\n"
             << "            size_t p_cap = warp_max<size_t>(64ULL, warp_min<size_t>(p_cnt * 2ULL, " << est_pp << "ULL));\n";
    }
    out_ << "            gm.reset(p_cap);\n"
         << "            auto ingest_ri = [&](const RadixItem& ri) {\n";
    if (rle) {
        out_ << "                gm.get_or_insert(ri.key, ri.hash).merge(ri.val);\n";
    } else {
        out_ << "                AggState& st = gm.get_or_insert(ri.key, ri.hash);\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai);
            if (is_dvec(a)) {
                std::string in2 = "                ";
                if (a.arg->nullable || a.filter != nullptr) { out_ << "                if (ri.vv" << aid << ") {\n"; in2 = "                    "; }
                out_ << in2 << "st.a" << aid << "_dvals.push_back(ri.v" << aid << ");\n";
                if (a.arg->nullable || a.filter != nullptr) out_ << "                }\n";
                continue;
            }
            if (a.func == "CPP_UDAF") {
                out_ << "                if (ri.uv" << aid << ") { " << a.udaf->cpp_fn_name << "::update(st.a" << aid << "_udaf";
                for (size_t k = 0; k < a.udaf_args.size(); ++k) out_ << ", ri.u" << aid << "_" << k;
                out_ << "); st.a" << aid << "_has = 1; }\n";
                continue;
            }
            if (a.func == "COUNT_STAR") {
                if (!agg_has_own_cnt(ai)) continue;
                if (a.filter != nullptr) out_ << "                if (ri.vv" << aid << ") st.a" << aid << " += 1;\n";
                else out_ << "                st.a" << aid << " += 1;\n";
                continue;
            }
            if (a.func == "STRING_AGG") {
                out_ << "                if (ri.vv" << aid << ") {\n";
                if (!a.order_by.empty()) {
                    out_ << "                    AggState::OrdItem_" << aid << " _oi{}; _oi.val = ri.v" << aid << ";\n";
                    for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                        if (a.order_by[ok_i].expr->nullable) out_ << "                    _oi.kv" << ok_i << " = ri.okv" << aid << "_" << ok_i << ";\n";
                        out_ << "                    _oi.k" << ok_i << " = ri.ok" << aid << "_" << ok_i << ";\n";
                    }
                    out_ << "                    st.a" << aid << "_oitems.push_back(_oi); if (!st.a" << aid << "_has) { st.a" << aid << "_sep = ri.s" << aid << "; st.a" << aid << "_has = 1; }\n";
                } else {
                    out_ << "                    st.a" << aid << "_parts.push_back(ri.v" << aid << "); if (!st.a" << aid << "_has) { st.a" << aid << "_sep = ri.s" << aid << "; st.a" << aid << "_has = 1; }\n";
                }
                out_ << "                }\n";
                continue;
            }
            if (a.func == "ARRAY_AGG" || a.func == "JSONB_AGG") {
                out_ << "                if (ri.vv" << aid << ") {\n";
                if (!a.order_by.empty()) {
                    out_ << "                    AggState::OrdItem_" << aid << " _oi{}; _oi.val = ri.v" << aid << ";\n";
                    for (size_t ok_i = 0; ok_i < a.order_by.size(); ++ok_i) {
                        if (a.order_by[ok_i].expr->nullable) out_ << "                    _oi.kv" << ok_i << " = ri.okv" << aid << "_" << ok_i << ";\n";
                        out_ << "                    _oi.k" << ok_i << " = ri.ok" << aid << "_" << ok_i << ";\n";
                    }
                    out_ << "                    st.a" << aid << "_oitems.push_back(warp_move(_oi)); st.a" << aid << "_has = 1;\n";
                } else {
                    out_ << "                    st.a" << aid << "_items.push_back(ri.v" << aid << "); st.a" << aid << "_has = 1;\n";
                }
                out_ << "                }\n";
                continue;
            }
            if (a.func == "ARG_MAX" || a.func == "ARG_MIN") {
                std::string cmp = (a.func == "ARG_MAX") ? gt_expr("ri.o" + aid, "st.a" + aid + "_ord", a.arg2->dtype)
                                                        : lt_expr("ri.o" + aid, "st.a" + aid + "_ord", a.arg2->dtype);
                out_ << "                if (ri.vv" << aid << " && (!st.a" << aid << "_has || " << cmp << ")) { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_ord = ri.o" << aid << "; st.a" << aid << "_has = 1; }\n";
                continue;
            }
            if (a.func == "COUNT" && !agg_has_own_cnt(ai)) continue;
            if (a.func == "SUM" && !agg_has_own_sum(ai)) continue;
            if (a.func == "AVG" && !agg_has_own_sum(ai) && !agg_has_own_cnt(ai)) continue;
            std::string in2 = "                ";
            if (a.arg->nullable || a.filter != nullptr) { out_ << "                if (ri.vv" << aid << ") {\n"; in2 = "                    "; }
            if (a.func == "COUNT") out_ << in2 << "st.a" << aid << " += 1;\n";
            else if (a.func == "SUM") {
                bool fits64 = is_scaled_i128_agg(ai) && ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                std::string sum_ct = is_scaled_i128_agg(ai) ? (fits64 ? "int64_t" : "__int128") : cpp_type_name(a.dtype);
                if (a.dtype == WarpType::DECIMAL128 && sum_ct == "__int128") {
                    out_ << in2 << "warp_checked_add_dec128(st.a" << aid << ", static_cast<__int128>(ri.v" << aid << "));" << (agg_elides_has(ai) ? "\n" : (" st.a" + aid + "_has = 1;\n"));
                } else {
                    out_ << in2 << "st.a" << aid << " += static_cast<" << sum_ct << ">(ri.v" << aid << ");" << (agg_elides_has(ai) ? "\n" : (" st.a" + aid + "_has = 1;\n"));
                }
            } else if (a.func == "AVG") {
                if (agg_has_own_sum(ai)) {
                    if (is_scaled_i128_agg(ai) || (a.arg && is_decimal(a.arg->dtype))) {
                        bool fits64 = is_scaled_i128_agg(ai) && ai < scaled_agg_fits_i64_.size() && scaled_agg_fits_i64_[ai] != 0;
                        out_ << in2 << "st.a" << aid << "_isum += static_cast<" << (fits64 ? "int64_t" : "__int128") << ">(ri.v" << aid << ");\n";
                    } else {
                        out_ << in2 << "st.a" << aid << "_sum += double(ri.v" << aid << ");\n";
                    }
                }
                if (agg_has_own_cnt(ai)) out_ << in2 << "st.a" << aid << "_cnt += 1;\n";
            }
            else if (a.func == "MIN") out_ << in2 << "if (!st.a" << aid << "_has || " << lt_expr("ri.v" + aid, "st.a" + aid, a.dtype) << ") { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
            else if (a.func == "MAX") out_ << in2 << "if (!st.a" << aid << "_has || " << gt_expr("ri.v" + aid, "st.a" + aid, a.dtype) << ") { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
            else if (a.func == "FIRST") out_ << in2 << "if (!st.a" << aid << "_has) { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
            else if (a.func == "LAST") out_ << in2 << "{ st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
            else if (a.func == "COUNT_DISTINCT") {
                if (is_gs_backed(a.arg->dtype) || is_nested(a.arg->dtype)) out_ << in2 << "st.a" << aid << "_vals.push_back(ri.v" << aid << ");\n";
                else out_ << in2 << "st.a" << aid << "_add(ri.v" << aid << ");\n";
            } else if (a.func == "STDDEV_SAMP" || a.func == "STDDEV_POP" || a.func == "VAR_SAMP" || a.func == "VAR_POP") {
                std::string dex = is_decimal(a.arg->dtype)
                    ? ("(static_cast<double>(ri.v" + aid + ") / " + cpp_double_lit(std::pow(10.0, a.arg->decimal_scale)) + ")")
                    : ("double(ri.v" + aid + ")");
                out_ << in2 << "{ double _wx = " << dex << "; st.a" << aid << "_cnt += 1; double _d1 = _wx - st.a" << aid << "_mean; st.a" << aid << "_mean += _d1 / double(st.a" << aid << "_cnt); double _d2 = _wx - st.a" << aid << "_mean; st.a" << aid << "_m2 += _d1 * _d2; }\n";
            } else if (a.func == "QUANTILE") {
                std::string dex = is_decimal(a.arg->dtype)
                    ? ("(static_cast<double>(ri.v" + aid + ") / " + cpp_double_lit(std::pow(10.0, a.arg->decimal_scale)) + ")")
                    : ("double(ri.v" + aid + ")");
                out_ << in2 << "st.a" << aid << "_vals.push_back(" << dex << ");\n";
            }
            if (a.arg->nullable || a.filter != nullptr) out_ << "                }\n";
        }
        if (!p_.fd_tracked_slots.empty()) {
            out_ << "                if (!st.fd_has) { st.fd_has = 1;";
            for (int32_t fds : p_.fd_tracked_slots) {
                out_ << " st.fd_r_" << fds << " = ri.fd_r_" << fds << ";";
            }
            out_ << " }\n";
        }
    }
    out_ << "            };\n"
         << "            for (unsigned t = 0; t < nthreads; ++t) {\n"
         << "                for (const auto& ri : t_parts[t][pid]) ingest_ri(ri);\n"
         << (spill ? "                WarpVec<RadixItem>().swap(t_parts[t][pid]);\n"
                   : "                t_parts[t][pid].clear();\n")
         << "            }\n";
    if (spill) {
        out_ << "            if (has_sp) {\n"
             << "                int rfd = ::open(sp_paths[pid].c_str(), O_RDONLY);\n"
             << "                if (rfd < 0) {\n"
             << "                    warp_report_io_error(\"warpdb: radix agg spill read open error\");\n"
             << "                    break;\n"
             << "                }\n"
             << "                int64_t total_rd = 0;\n";
        if (varlen_ri) {
            out_ << "                WarpSpillReader rrd(rfd, 32768ULL);\n"
                 << "                for (;;) {\n"
                 << "                    if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
                 << "                    int hm = rrd.has_more();\n"
                 << "                    if (hm <= 0) { if (hm < 0) warp_report_io_error(\"warpdb: radix agg spill read error\"); break; }\n"
                 << "                    RadixItem _ri{};\n"
                 << "                    if (!radix_read_item(rrd, _ri)) { warp_report_io_error(\"warpdb: radix agg spill read error\"); break; }\n"
                 << "                    total_rd++;\n"
                 << "                    ingest_ri(_ri);\n"
                 << "                }\n";
        } else {
            out_ << "                WarpVec<RadixItem> rbuf(sp_rbuf_n);\n"
                 << "                for (;;) {\n"
                 << "                    if (WARP_CANCELLED() || warp_has_io_error()) break;\n"
                 << "                    size_t got = 0;\n"
                 << "                    if (!warp_spill_read_some_checked(rfd, rbuf.data(), rbuf.size() * sizeof(RadixItem), got) || (got % sizeof(RadixItem)) != 0) {\n"
                 << "                        warp_report_io_error(\"warpdb: radix agg spill read error\");\n"
                 << "                        break;\n"
                 << "                    }\n"
                 << "                    size_t rn = got / sizeof(RadixItem);\n"
                 << "                    if (rn == 0) break;\n"
                 << "                    total_rd += static_cast<int64_t>(rn);\n"
                 << "                    for (size_t k = 0; k < rn; ++k) ingest_ri(rbuf[k]);\n"
                 << "                }\n";
        }
        out_ << "                ::close(rfd);\n"
             << "                if (!WARP_CANCELLED() && !warp_has_io_error() && total_rd != sp_counts[pid]) {\n"
             << "                    warp_report_io_error(\"warpdb: radix agg spill truncated read\");\n"
             << "                    break;\n"
             << "                }\n"
             << "                ::unlink(sp_paths[pid].c_str());\n"
             << "            }\n";
    }
    int64_t radix_topk = (!p_.order_by.empty() && p_.limit.has_value() && (*p_.limit + p_.offset) > 0 &&
                          (*p_.limit + p_.offset) <= 4096 && !p_.distinct && p_.distinct_on_cols.empty())
                             ? (*p_.limit + p_.offset)
                             : 0;
    if (radix_topk > 0) {
        out_ << "            auto& rows = part_rows[pid]; rows.reserve(" << radix_topk << "ULL); OutputRowLess _tk_cmp{};\n";
    } else {
        out_ << "            auto& rows = part_rows[pid]; rows.reserve(gm.count);\n";
    }
    out_ << "            for (size_t _si = 0; _si < gm.cur_cap; ++_si) {\n"
         << "                auto& e = gm.slots[_si];\n"
         << "                if (!e.hash) continue;\n"
         << (need_fin ? "                e.val.finalize();\n" : "")
         << "                const GroupKey& gk = e.key; AggState& st = e.val;\n";
    emit_group_entry_to_row("                ", radix_topk);
    out_ << "            }\n        }\n    };\n";
    if (spill) {
        out_ << "    unsigned sp_wt = static_cast<unsigned>(warp_max<uint64_t>(1ULL, warp_min<uint64_t>(nthreads, g_mem_limit / (16ULL * 1024ULL * 1024ULL) + 1ULL)));\n"
             << "    warp_parallel(sp_wt, p_worker);\n"
             << "    for (size_t p = 0; p < kParts; ++p) if (!sp_paths[p].empty()) ::unlink(sp_paths[p].c_str());\n";
    } else {
        out_ << "    unsigned pt = static_cast<unsigned>(warp_max<int64_t>(1LL, warp_min<int64_t>(nthreads, (t_rows[0] + 4095LL) / 4096LL)));\n"
             << "    warp_parallel(pt, p_worker);\n";
    }
    out_ << "    size_t total_out = 0; for (auto& pr : part_rows) total_out += pr.size();\n"
         << "    WarpVec<OutputRow> rows; rows.reserve(total_out);\n"
         << "    for (auto& pr : part_rows) rows.insert(rows.end(), pr.begin(), pr.end());\n";
}

void Codegen::emit_window_pipeline() {
    auto same_col_expr = [](const ExprIRPtr& a, const ExprIRPtr& b) -> bool {
        return a && b && a->kind == ExprIR::Kind::ColRef && b->kind == ExprIR::Kind::ColRef &&
               a->table_slot == b->table_slot && a->col_index == b->col_index && a->dtype == b->dtype;
    };
    auto same_win_sort = [&](size_t a_idx, size_t b_idx) -> bool {
        const auto& wa = p_.windows[a_idx];
        const auto& wb = p_.windows[b_idx];
        if (wa.partition_by.size() != wb.partition_by.size() || wa.order_by.size() != wb.order_by.size()) return false;
        for (size_t pi = 0; pi < wa.partition_by.size(); ++pi) {
            if (!same_col_expr(wa.partition_by[pi], wb.partition_by[pi])) return false;
        }
        for (size_t oi = 0; oi < wa.order_by.size(); ++oi) {
            if (!same_col_expr(wa.order_by[oi].expr, wb.order_by[oi].expr)) return false;
            if (wa.order_by[oi].desc != wb.order_by[oi].desc || wa.order_by[oi].nulls_first != wb.order_by[oi].nulls_first) return false;
        }
        return true;
    };

    // Check if all window specs share identical PARTITION BY keys for 1-pass parallel partitioned execution!
    bool can_hash_part = !p_.windows.empty() && !p_.windows[0].partition_by.empty();
    if (can_hash_part) {
        for (size_t wi = 1; wi < p_.windows.size(); ++wi) {
            if (p_.windows[wi].partition_by.size() != p_.windows[0].partition_by.size()) { can_hash_part = false; break; }
            for (size_t pi = 0; pi < p_.windows[0].partition_by.size(); ++pi) {
                if (!same_col_expr(p_.windows[wi].partition_by[pi], p_.windows[0].partition_by[pi])) {
                    can_hash_part = false; break;
                }
            }
        }
    }

    // Check if we can use Dense Direct-Partition Parallel CSR (single bounded integer partition key on probe table, no joins/filter!)
    bool dense_win_csr = false;
    int64_t dw_lo = 0, dw_hi = 0;
    if (can_hash_part && p_.joins.empty() && !p_.probe_filter && !p_.post_join_filter && !p_.has_unnest &&
        p_.probe_table->tombstone_file.empty() && p_.zone_maps.pruned_row_groups == 0 &&
        p_.windows[0].partition_by.size() == 1) {
        const auto& pk = p_.windows[0].partition_by[0];
        if (pk->kind == ExprIR::Kind::ColRef && pk->table_slot == 0 && !pk->nullable && is_integer(pk->dtype)) {
            const auto& cm = p_.probe_table->columns[static_cast<size_t>(pk->col_index)];
            bool all_ok = !cm.zone_maps.empty() &&
                          cm.zone_maps.size() == static_cast<size_t>(p_.probe_table->num_row_groups());
            bool any_b = false;
            if (all_ok) {
                for (const auto& z : cm.zone_maps) {
                    if (!z.has_bounds || z.is_float) { all_ok = false; break; }
                    if (!any_b) { dw_lo = z.min_i; dw_hi = z.max_i; any_b = true; }
                    else { if (z.min_i < dw_lo) dw_lo = z.min_i; if (z.max_i > dw_hi) dw_hi = z.max_i; }
                }
            }
            if (all_ok && any_b && dw_hi >= dw_lo) {
                uint64_t diff = static_cast<uint64_t>(dw_hi) - static_cast<uint64_t>(dw_lo);
                if (diff >= 1ULL && diff < 4096ULL) dense_win_csr = true;
            }
        }
    }

    auto emit_winrow_fill = [&](std::vector<std::string>& body) {
        body.push_back("WinRow wr{}; wr.r0 = i;");
        for (size_t j = 0; j < p_.joins.size(); ++j) {
            body.push_back("wr.r" + std::to_string(j + 1) + " = r_" + std::to_string(j + 1) + ";");
        }
        for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
            const auto& ws = p_.windows[wi];
            std::string w = std::to_string(wi);
            for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                auto [pv, pok] = emit_expr(ws.partition_by[pi], body);
                WarpType dt = ws.partition_by[pi]->dtype;
                std::string cv = (dt == WarpType::GERMAN_STRING || is_nested(dt)) ? pv : ("static_cast<" + std::string(cpp_type_name(dt)) + ">(" + pv + ")");
                if (ws.partition_by[pi]->nullable) {
                    std::string zv = cpp_zero_val(dt);
                    body.push_back("wr.wpv" + w + "_" + std::to_string(pi) + " = (" + pok + ") ? 1 : 0;");
                    body.push_back("wr.wp" + w + "_" + std::to_string(pi) + " = wr.wpv" + w + "_" + std::to_string(pi) + " ? " + cv + " : " + zv + ";");
                } else {
                    body.push_back("wr.wp" + w + "_" + std::to_string(pi) + " = " + cv + ";");
                }
            }
            for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                auto [ov, ook] = emit_expr(ws.order_by[oi].expr, body);
                std::string cv = (ws.order_by[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(ws.order_by[oi].expr->dtype)) + ">(" + ov + ")");
                body.push_back("wr.wo" + w + "_" + std::to_string(oi) + " = " + cv + ";");
                if (ws.order_by[oi].expr->nullable) body.push_back("wr.wov" + w + "_" + std::to_string(oi) + " = (" + ook + ") ? 1 : 0;");
            }
            if (ws.arg) {
                auto [av, aok] = emit_expr(ws.arg, body);
                std::string cv = (ws.arg->dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(ws.arg->dtype)) + ">(" + av + ")");
                body.push_back("wr.wa" + w + " = " + cv + ";");
                if (ws.arg->nullable) body.push_back("wr.wav" + w + " = (" + aok + ") ? 1 : 0;");
            }
            if (ws.default_expr) {
                auto [dv, dok] = emit_expr(ws.default_expr, body);
                std::string cv = (ws.default_expr->dtype == WarpType::GERMAN_STRING) ? dv : ("static_cast<" + std::string(cpp_type_name(ws.default_expr->dtype)) + ">(" + dv + ")");
                body.push_back("wr.wd" + w + " = " + cv + ";");
                if (ws.default_expr->nullable) body.push_back("wr.wdv" + w + " = (" + dok + ") ? 1 : 0;");
            }
        }
    };

    if (dense_win_csr) {
        uint64_t wspan = static_cast<uint64_t>(dw_hi) - static_cast<uint64_t>(dw_lo) + 1ULL;
        std::string pk_load = emit_col_load_expr(0, p_.windows[0].partition_by[0]->col_index, "i");
        out_ << "    constexpr int64_t kDWLo = " << cpp_i64_lit(dw_lo) << ";\n"
             << "    constexpr size_t kWParts = " << wspan << "ULL;\n"
             << "    unsigned wbt = (t_rows[0] >= 65536) ? nthreads : 1U;\n"
             << "    WarpVec<WarpVec<uint32_t>> dw_cnt(wbt, WarpVec<uint32_t>(kWParts, 0U));\n"
             << "    auto dw_cnt_fn = [&](unsigned tid) {\n"
             << "        int64_t rlo = (t_rows[0] * tid) / wbt;\n"
             << "        int64_t rhi = (t_rows[0] * (tid + 1)) / wbt;\n"
             << "        uint32_t* __restrict c = dw_cnt[tid].data();\n"
             << "        for (int64_t i = rlo; i < rhi; ++i) {\n"
             << "            uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << pk_load << ")) - static_cast<uint64_t>(kDWLo);\n"
             << "            if (u < kWParts) ++c[u];\n"
             << "        }\n    };\n"
             << "    warp_parallel(wbt, dw_cnt_fn);\n"
             << "    WarpVec<size_t> dw_off(kWParts + 1, 0);\n"
             << "    size_t dw_tot = 0;\n"
             << "    for (size_t b = 0; b < kWParts; ++b) {\n"
             << "        dw_off[b] = dw_tot;\n"
             << "        for (unsigned t = 0; t < wbt; ++t) { uint32_t cnt = dw_cnt[t][b]; dw_cnt[t][b] = static_cast<uint32_t>(dw_tot); dw_tot += cnt; }\n"
             << "    }\n"
             << "    dw_off[kWParts] = dw_tot;\n"
             << "    int32_t* dw_rows = dw_tot ? static_cast<int32_t*>(warp_malloc(dw_tot * sizeof(int32_t))) : nullptr;\n"
             << "    auto dw_scat_fn = [&](unsigned tid) {\n"
             << "        int64_t rlo = (t_rows[0] * tid) / wbt;\n"
             << "        int64_t rhi = (t_rows[0] * (tid + 1)) / wbt;\n"
             << "        uint32_t* __restrict pos = dw_cnt[tid].data();\n"
             << "        int32_t* __restrict dst = dw_rows;\n"
             << "        for (int64_t i = rlo; i < rhi; ++i) {\n"
             << "            uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << pk_load << ")) - static_cast<uint64_t>(kDWLo);\n"
             << "            if (u < kWParts) dst[pos[u]++] = static_cast<int32_t>(i);\n"
             << "        }\n    };\n"
             << "    warp_parallel(wbt, dw_scat_fn);\n"
             << "    WarpVec<WarpVec<OutputRow>> wp_out(kWParts);\n"
             << "    WarpAtomic<size_t> next_wp{0};\n"
             << "    auto w_worker = [&](unsigned) {\n";
        emit_hoist_worker_ptrs("        ", false);
        out_ << "        WarpVec<WinRow> buf_vec;\n"
             << "        for (;;) {\n"
             << "            size_t pid = next_wp.fetch_add(1, WARP_MO_RELAXED);\n"
             << "            if (pid >= kWParts) break;\n"
             << "            size_t b_lo = dw_off[pid], b_hi = dw_off[pid + 1];\n"
             << "            size_t b_sz = b_hi - b_lo;\n"
             << "            if (b_sz == 0) continue;\n"
             << "            buf_vec.resize(b_sz);\n"
             << "            for (size_t _k = 0; _k < b_sz; ++_k) {\n"
             << "                int64_t i = static_cast<int64_t>(dw_rows[b_lo + _k]);\n";
        std::vector<std::string> body;
        emit_winrow_fill(body);
        for (const auto& s : body) out_ << "                " << s << "\n";
        out_ << "                buf_vec[_k] = wr;\n"
             << "            }\n"
             << "            WinRow* buf = buf_vec.data();\n";
    } else {
        size_t n_parts = can_hash_part ? 64 : 1;
        out_ << "    constexpr size_t kWParts = " << n_parts << ";\n"
             << "    WarpVec<WarpVec<WarpVec<WinRow>>> tw_parts(nthreads);\n"
             << "    size_t wres_p = (t_rows[0] >= 65536) ? 256ULL : 0ULL;\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) { tw_parts[t].resize(kWParts); if (wres_p) for (size_t p = 0; p < kWParts; ++p) tw_parts[t][p].reserve(wres_p); }\n"
             << "    WarpAtomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n";
        emit_hoist_worker_ptrs("        ", false);
        out_ << "        auto& my_p = tw_parts[tid];\n"
             << "        for (;;) {\n"
             << "            size_t pos = next_rg.fetch_add(1, WARP_MO_RELAXED);\n"
             << "            if (pos >= active_rgs.size()) break;\n"
             << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
             << "            int64_t hi = warp_min(t_rows[0], lo + rg_size);\n"
             << "            for (int64_t i = lo; i < hi; ++i) {\n";
        std::vector<std::string> body;
        emit_winrow_fill(body);
        if (can_hash_part) {
            body.push_back("uint64_t wh = 0x517cc1b727220a95ULL;");
            for (size_t pi = 0; pi < p_.windows[0].partition_by.size(); ++pi) {
                std::ostringstream hos;
                emit_hash_field(hos, "wr.wp0_" + std::to_string(pi), p_.windows[0].partition_by[pi]->dtype, "wp" + std::to_string(pi));
                std::string hs = hos.str();
                size_t ppos = 0;
                while ((ppos = hs.find("h = warp_mix64(h ^", ppos)) != std::string::npos) {
                    hs.replace(ppos, 18, "wh = warp_mix64(wh ^");
                    ppos += 20;
                }
                if (p_.windows[0].partition_by[pi]->nullable) {
                    body.push_back("if (wr.wpv0_" + std::to_string(pi) + ") { " + hs + " } else { wh = warp_mix64(wh ^ 0x9e3779b9ULL); }");
                } else {
                    body.push_back(hs);
                }
            }
            body.push_back("my_p[wh >> 58].push_back(wr);");
        } else {
            body.push_back("my_p[0].push_back(wr);");
        }
        emit_probe_pipeline(body, "                ");
        out_ << "            }\n        }\n    };\n";
        emit_thread_launch();
        if (has_full_or_right_join()) {
            out_ << "    { auto& my_p = tw_parts[0];\n";
            emit_unmatched_outer_joins(body, "    ");
            out_ << "    }\n";
        }

        out_ << "    WarpVec<WarpVec<OutputRow>> wp_out(kWParts);\n"
             << "    WarpAtomic<size_t> next_wp{0};\n"
             << "    auto w_worker = [&](unsigned) {\n";
        emit_hoist_worker_ptrs("        ", false);
        out_ << "        for (;;) {\n"
             << "            size_t pid = next_wp.fetch_add(1, WARP_MO_RELAXED);\n"
             << "            if (pid >= kWParts) break;\n"
             << "            size_t tot = 0; for (unsigned t = 0; t < nthreads; ++t) tot += tw_parts[t][pid].size();\n"
             << "            if (tot == 0) continue;\n"
             << "            WarpVec<WinRow> buf_vec; buf_vec.reserve(tot);\n"
             << "            for (unsigned t = 0; t < nthreads; ++t) {\n"
             << "                buf_vec.insert(buf_vec.end(), tw_parts[t][pid].begin(), tw_parts[t][pid].end());\n"
             << "                WarpVec<WinRow>().swap(tw_parts[t][pid]);\n"
             << "            }\n"
             << "            WinRow* buf = buf_vec.data();\n"
             << "            size_t b_sz = buf_vec.size();\n";
    }

    for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
        const auto& ws = p_.windows[wi];
        std::string w = std::to_string(wi);
        bool skip_sort = (wi > 0 && same_win_sort(wi - 1, wi));
        auto is_radix_key = [](const ExprIRPtr& e) -> bool {
            return e && !e->nullable && (is_integer(e->dtype) || is_float(e->dtype) || e->dtype == WarpType::BOOL);
        };
        auto emit_u64_key = [](const std::string& expr, WarpType dt, bool desc) -> std::string {
            std::string u;
            if (is_float(dt)) {
                u = "warp_f64_radix_key(static_cast<double>(" + expr + "))";
            } else if (dt == WarpType::BOOL) {
                u = "static_cast<uint64_t>(" + expr + ")";
            } else {
                u = "(static_cast<uint64_t>(static_cast<int64_t>(" + expr + ")) ^ (1ULL << 63))";
            }
            return desc ? ("(~(" + u + "))") : u;
        };
        bool need_part_sort = !ws.partition_by.empty() && !dense_win_csr;
        bool need_ord_sort = !ws.order_by.empty();
        bool can_radix_sort = (!skip_sort && (!need_part_sort || (ws.partition_by.size() == 1 && is_radix_key(ws.partition_by[0]))) &&
                               (!need_ord_sort || (ws.order_by.size() == 1 && is_radix_key(ws.order_by[0].expr))) &&
                               (need_part_sort || need_ord_sort));
        if (can_radix_sort) {
            bool two_keys = (need_part_sort && need_ord_sort);
            out_ << "            if (b_sz >= 256) {\n";
            if (two_keys) {
                std::string kh = emit_u64_key("buf[k].wp" + w + "_0", ws.partition_by[0]->dtype, false);
                std::string kl = emit_u64_key("buf[k].wo" + w + "_0", ws.order_by[0].expr->dtype, ws.order_by[0].desc);
                out_ << "                struct RRec { uint64_t hi; uint64_t lo; uint32_t idx; };\n"
                     << "                WarpVec<RRec> rsrc(b_sz), rtmp(b_sz);\n"
                     << "                uint64_t f_hi = 0, f_lo = 0, d_hi = 0, d_lo = 0;\n"
                     << "                for (size_t k = 0; k < b_sz; ++k) {\n"
                     << "                    uint64_t kh = " << kh << ";\n"
                     << "                    uint64_t kl = " << kl << ";\n"
                     << "                    rsrc[k] = {kh, kl, static_cast<uint32_t>(k)};\n"
                     << "                    if (k == 0) { f_hi = kh; f_lo = kl; } else { d_hi |= (kh ^ f_hi); d_lo |= (kl ^ f_lo); }\n"
                     << "                }\n"
                     << "                auto rpass = [&](int shift, bool use_hi) {\n"
                     << "                    uint32_t cnt[256] = {};\n"
                     << "                    if (use_hi) { for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].hi >> shift) & 0xFFU]; }\n"
                     << "                    else { for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].lo >> shift) & 0xFFU]; }\n"
                     << "                    uint32_t sum = 0; for (int b = 0; b < 256; ++b) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }\n"
                     << "                    if (use_hi) { for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].hi >> shift) & 0xFFU]++] = rsrc[k]; }\n"
                     << "                    else { for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].lo >> shift) & 0xFFU]++] = rsrc[k]; }\n"
                     << "                    rsrc.swap(rtmp);\n"
                     << "                };\n"
                     << "                for (int sh = 0; sh < 64; sh += 8) if ((d_lo >> sh) & 0xFFULL) rpass(sh, false);\n"
                     << "                for (int sh = 0; sh < 64; sh += 8) if ((d_hi >> sh) & 0xFFULL) rpass(sh, true);\n"
                     << "                WarpVec<WinRow> sbuf(b_sz);\n"
                     << "                for (size_t k = 0; k < b_sz; ++k) sbuf[k] = warp_move(buf[rsrc[k].idx]);\n"
                     << "                buf_vec.swap(sbuf); buf = buf_vec.data();\n";
            } else {
                std::string k1 = need_part_sort
                                     ? emit_u64_key("buf[k].wp" + w + "_0", ws.partition_by[0]->dtype, false)
                                     : emit_u64_key("buf[k].wo" + w + "_0", ws.order_by[0].expr->dtype, ws.order_by[0].desc);
                out_ << "                struct RRec { uint64_t key; uint32_t idx; };\n"
                     << "                WarpVec<RRec> rsrc(b_sz), rtmp(b_sz);\n"
                     << "                uint64_t f_k = 0, d_k = 0;\n"
                     << "                for (size_t k = 0; k < b_sz; ++k) {\n"
                     << "                    uint64_t kv = " << k1 << ";\n"
                     << "                    rsrc[k] = {kv, static_cast<uint32_t>(k)};\n"
                     << "                    if (k == 0) f_k = kv; else d_k |= (kv ^ f_k);\n"
                     << "                }\n"
                     << "                for (int sh = 0; sh < 64; sh += 8) {\n"
                     << "                    if (!((d_k >> sh) & 0xFFULL)) continue;\n"
                     << "                    uint32_t cnt[256] = {};\n"
                     << "                    for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].key >> sh) & 0xFFU];\n"
                     << "                    uint32_t sum = 0; for (int b = 0; b < 256; ++b) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }\n"
                     << "                    for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].key >> sh) & 0xFFU]++] = rsrc[k];\n"
                     << "                    rsrc.swap(rtmp);\n"
                     << "                }\n"
                     << "                WarpVec<WinRow> sbuf(b_sz);\n"
                     << "                for (size_t k = 0; k < b_sz; ++k) sbuf[k] = warp_move(buf[rsrc[k].idx]);\n"
                     << "                buf_vec.swap(sbuf); buf = buf_vec.data();\n";
            }
            out_ << "            } else {\n";
        }
        if (!skip_sort && (need_part_sort || need_ord_sort)) {
            out_ << "            warp_sort(buf, buf + b_sz, [](const WinRow& a, const WinRow& b) {\n";
            if (need_part_sort) {
                for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                    std::string f = "wp" + w + "_" + std::to_string(pi);
                    std::string fv = "wpv" + w + "_" + std::to_string(pi);
                    WarpType dt = ws.partition_by[pi]->dtype;
                    if (ws.partition_by[pi]->nullable) {
                        out_ << "                if (a." << fv << " != b." << fv << ") return a." << fv << " > b." << fv << ";\n";
                        out_ << "                if (a." << fv << ") {\n";
                    }
                    if (is_gs_backed(dt)) {
                        out_ << "                int c = gs_cmp(a." << f << ", b." << f << "); if (c != 0) return c < 0;\n";
                    } else if (is_nested(dt)) {
                        out_ << "                if (!wn_eq(a." << f << ", b." << f << ")) return wn_lt(a." << f << ", b." << f << ");\n";
                    } else if (is_float(dt)) {
                        std::string feq = (dt == WarpType::FLOAT32) ? "warp_f32_eq" : "warp_f64_eq";
                        std::string flt = (dt == WarpType::FLOAT32) ? "warp_f32_lt" : "warp_f64_lt";
                        out_ << "                if (!" << feq << "(a." << f << ", b." << f << ")) return " << flt << "(a." << f << ", b." << f << ");\n";
                    } else {
                        out_ << "                if (a." << f << " != b." << f << ") return a." << f << " < b." << f << ";\n";
                    }
                    if (ws.partition_by[pi]->nullable) out_ << "                }\n";
                }
            }
            for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                std::string f = "wo" + w + "_" + std::to_string(oi);
                std::string fv = "wov" + w + "_" + std::to_string(oi);
                WarpType dt = ws.order_by[oi].expr->dtype;
                if (ws.order_by[oi].expr->nullable) {
                    out_ << "                if (a." << fv << " != b." << fv << ") return " << (ws.order_by[oi].nulls_first ? ("a." + fv + " == 0") : ("a." + fv + " != 0")) << ";\n";
                    out_ << "                if (a." << fv << ") {\n";
                }
                if (is_gs_backed(dt)) {
                    out_ << "                int c = gs_cmp(a." << f << ", b." << f << "); if (c != 0) return c " << (ws.order_by[oi].desc ? "> 0" : "< 0") << ";\n";
                } else if (is_nested(dt)) {
                    out_ << "                if (!wn_eq(a." << f << ", b." << f << ")) return " << (ws.order_by[oi].desc ? ("wn_lt(b." + f + ", a." + f + ")") : ("wn_lt(a." + f + ", b." + f + ")")) << ";\n";
                } else if (is_float(dt)) {
                    std::string feq = (dt == WarpType::FLOAT32) ? "warp_f32_eq" : "warp_f64_eq";
                    std::string flt = (dt == WarpType::FLOAT32) ? "warp_f32_lt" : "warp_f64_lt";
                    out_ << "                if (!" << feq << "(a." << f << ", b." << f << ")) return "
                         << (ws.order_by[oi].desc ? (flt + "(b." + f + ", a." + f + ")") : (flt + "(a." + f + ", b." + f + ")")) << ";\n";
                } else {
                    out_ << "                if (a." << f << " != b." << f << ") return a." << f << " " << (ws.order_by[oi].desc ? ">" : "<") << " b." << f << ";\n";
                }
                if (ws.order_by[oi].expr->nullable) out_ << "                }\n";
            }
            out_ << "                return a.r0 < b.r0;\n            });\n";
            if (can_radix_sort) out_ << "            }\n";
        }

        // Evaluate window function `wi` per contiguous partition run `[p_lo, p_hi)`
        out_ << "            for (size_t p_lo = 0; p_lo < b_sz; ) {\n"
             << "                size_t p_hi = p_lo + 1;\n";
        if (!ws.partition_by.empty() && !dense_win_csr) {
            out_ << "                while (p_hi < b_sz";
            for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                std::string f = "wp" + w + "_" + std::to_string(pi);
                std::string fv = "wpv" + w + "_" + std::to_string(pi);
                std::string eq = eq_expr("buf[p_lo]." + f, "buf[p_hi]." + f, ws.partition_by[pi]->dtype);
                if (ws.partition_by[pi]->nullable) {
                    out_ << " && (buf[p_lo]." << fv << " == buf[p_hi]." << fv << " && (!buf[p_lo]." << fv << " || " << eq << "))";
                } else {
                    out_ << " && " << eq;
                }
            }
            out_ << ") ++p_hi;\n";
        } else {
            out_ << "                p_hi = b_sz;\n";
        }

        auto emit_order_eq = [&](const std::string& ia, const std::string& ib) -> std::string {
            if (ws.order_by.empty()) return "true";
            std::string cond;
            for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                if (oi) cond += " && ";
                std::string f = "wo" + w + "_" + std::to_string(oi);
                std::string fv = "wov" + w + "_" + std::to_string(oi);
                std::string eq = eq_expr("buf[" + ia + "]." + f, "buf[" + ib + "]." + f, ws.order_by[oi].expr->dtype);
                if (ws.order_by[oi].expr->nullable) cond += "(buf[" + ia + "]." + fv + " == buf[" + ib + "]." + fv + " && (!buf[" + ia + "]." + fv + " || " + eq + "))";
                else cond += eq;
            }
            return cond;
        };

        auto fb_is_zero = [](const FrameBoundAst& fb) -> bool {
            if (fb.is_interval) {
                return fb.interval_offset.months == 0 && fb.interval_offset.days == 0 && fb.interval_offset.micros == 0;
            }
            return fb.offset == 0;
        };
        auto is_zero_or_unbounded = [&](const FrameBoundAst& fb) -> bool {
            return fb.kind == FrameBoundAst::Kind::UnboundedPreceding ||
                   fb.kind == FrameBoundAst::Kind::UnboundedFollowing ||
                   fb.kind == FrameBoundAst::Kind::CurrentRow ||
                   ((fb.kind == FrameBoundAst::Kind::Preceding || fb.kind == FrameBoundAst::Kind::Following) && fb_is_zero(fb));
        };
        auto is_cur_peer_bound = [&](const FrameBoundAst& fb) -> bool {
            return fb.kind == FrameBoundAst::Kind::CurrentRow ||
                   ((fb.kind == FrameBoundAst::Kind::Preceding || fb.kind == FrameBoundAst::Kind::Following) && fb_is_zero(fb));
        };
        auto emit_range_peer_loop = [&](auto&& emit_frame_body) {
            bool peer_only = is_zero_or_unbounded(ws.frame_start) && is_zero_or_unbounded(ws.frame_end);
            if (!peer_only) {
                if (ws.order_by.size() != 1) {
                    throw std::runtime_error("RANGE frame with non-zero offset requires exactly one ORDER BY expression");
                }
                WarpType odt = ws.order_by[0].expr->dtype;
                const bool otemp = (odt == WarpType::DATE32 || odt == WarpType::TIMESTAMP || odt == WarpType::TIMESTAMPTZ);
                if (!is_integer(odt) && !is_float(odt) && !is_decimal(odt) && !otemp) {
                    throw std::runtime_error("RANGE frame with non-zero offset requires a numeric or temporal ORDER BY expression");
                }
                const bool onull = ws.order_by[0].expr->nullable;
                const bool odesc = ws.order_by[0].desc;
                const bool ofloat = is_float(odt);
                const bool odec = is_decimal(odt);
                const int32_t oscale = ws.order_by[0].expr->decimal_scale;
                const std::string ofld = "wo" + w + "_0";
                const std::string ovfld = "wov" + w + "_0";
                const std::string vtype = otemp ? "int64_t" : (ofloat ? "double" : "__int128");
                auto valid_ord = [&](const std::string& ix) -> std::string {
                    if (onull && ofloat) return "(buf[" + ix + "]." + ovfld + " != 0 && !warp_isnan(buf[" + ix + "]." + ofld + "))";
                    if (onull) return "(buf[" + ix + "]." + ovfld + " != 0)";
                    if (ofloat) return "(!warp_isnan(buf[" + ix + "]." + ofld + "))";
                    return "true";
                };
                auto ord_val = [&](const std::string& ix) -> std::string {
                    if (odt == WarpType::DATE32) return "(static_cast<int64_t>(buf[" + ix + "]." + ofld + ") * 86400000000LL)";
                    return "static_cast<" + vtype + ">(buf[" + ix + "]." + ofld + ")";
                };
                auto off_lit = [&](int64_t off) -> std::string {
                    if (ofloat) return cpp_double_lit(static_cast<double>(off));
                    if (odec && oscale > 0) return "(static_cast<__int128>(" + cpp_i64_lit(off) + ") * " + cpp_pow10_i128_lit(oscale) + ")";
                    return "static_cast<__int128>(" + cpp_i64_lit(off) + ")";
                };
                auto emit_bound_expr = [&](const FrameBoundAst& fb, bool add_off, const std::string& bvar) {
                    if (otemp) {
                        int64_t clamped_d = fb.offset;
                        if (clamped_d > INT32_MAX) clamped_d = INT32_MAX;
                        if (clamped_d < INT32_MIN) clamped_d = INT32_MIN;
                        WarpInterval iv = fb.is_interval
                            ? fb.interval_offset
                            : WarpInterval{0, static_cast<int32_t>(clamped_d), 0};
                        std::string iv_lit = "WarpInterval{" + std::to_string(iv.months) + ", " +
                                             std::to_string(iv.days) + ", " + cpp_i64_lit(iv.micros) + "}";
                        std::string clamp_v = add_off ? "INT64_MAX" : "INT64_MIN";
                        if (odt == WarpType::DATE32) {
                            out_ << "                        { bool _iok = false; int64_t " << bvar
                                 << " = warp_date_add_iv(buf[k]." << ofld << ", " << iv_lit << ", "
                                 << (add_off ? "false" : "true") << ", _iok); if (!_iok) " << bvar << " = " << clamp_v << ";\n";
                        } else {
                            out_ << "                        { bool _iok = false; int64_t " << bvar
                                 << " = warp_ts_add_iv(buf[k]." << ofld << ", " << iv_lit << ", "
                                 << (add_off ? "false" : "true") << ", _iok); if (!_iok) " << bvar << " = " << clamp_v << ";\n";
                        }
                    } else {
                        std::string be = "(_cur " + std::string(add_off ? "+" : "-") + " " + off_lit(fb.offset) + ")";
                        out_ << "                        { " << vtype << " " << bvar << " = " << be << ";\n";
                    }
                };
                out_ << "                size_t _nn_lo = p_lo, _nn_hi = p_hi;\n"
                     << "                while (_nn_lo < _nn_hi && !(" << valid_ord("_nn_lo") << ")) ++_nn_lo;\n"
                     << "                while (_nn_hi > _nn_lo && !(" << valid_ord("_nn_hi - 1") << ")) --_nn_hi;\n";
                out_ << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                     << "                    size_t peer_hi = k + 1;\n"
                     << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n"
                     << "                    int64_t flo = static_cast<int64_t>(k);\n"
                     << "                    int64_t fhi = static_cast<int64_t>(peer_hi) - 1;\n"
                     << "                    if (!(" << valid_ord("k") << ")) {\n";
                if (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding) out_ << "                        flo = static_cast<int64_t>(p_lo);\n";
                else if (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedFollowing) out_ << "                        flo = static_cast<int64_t>(p_hi);\n";
                else out_ << "                        flo = static_cast<int64_t>(k);\n";
                if (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing) out_ << "                        fhi = static_cast<int64_t>(p_hi) - 1;\n";
                else if (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedPreceding) out_ << "                        fhi = static_cast<int64_t>(p_lo) - 1;\n";
                else out_ << "                        fhi = static_cast<int64_t>(peer_hi) - 1;\n";
                out_ << "                    } else {\n";
                if (!otemp) out_ << "                        " << vtype << " _cur = " << ord_val("k") << ";\n";
                // Start bound
                if (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding) {
                    out_ << "                        flo = static_cast<int64_t>(p_lo);\n";
                } else if (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedFollowing) {
                    out_ << "                        flo = static_cast<int64_t>(p_hi);\n";
                } else if (is_cur_peer_bound(ws.frame_start)) {
                    out_ << "                        flo = static_cast<int64_t>(k);\n";
                } else {
                    bool add_off = (ws.frame_start.kind == FrameBoundAst::Kind::Preceding) ? odesc : !odesc;
                    std::string cmp_op = odesc ? ">" : "<";
                    emit_bound_expr(ws.frame_start, add_off, "_sb");
                    out_ << "                          size_t _bl = _nn_lo, _bh = _nn_hi;\n"
                         << "                          while (_bl < _bh) { size_t _bm = _bl + ((_bh - _bl) >> 1); if (" << ord_val("_bm") << " " << cmp_op << " _sb) _bl = _bm + 1; else _bh = _bm; }\n"
                         << "                          flo = static_cast<int64_t>(_bl); }\n";
                }
                // End bound
                if (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing) {
                    out_ << "                        fhi = static_cast<int64_t>(p_hi) - 1;\n";
                } else if (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedPreceding) {
                    out_ << "                        fhi = static_cast<int64_t>(p_lo) - 1;\n";
                } else if (is_cur_peer_bound(ws.frame_end)) {
                    out_ << "                        fhi = static_cast<int64_t>(peer_hi) - 1;\n";
                } else {
                    bool add_off = (ws.frame_end.kind == FrameBoundAst::Kind::Preceding) ? odesc : !odesc;
                    std::string cmp_op = odesc ? ">=" : "<=";
                    emit_bound_expr(ws.frame_end, add_off, "_eb");
                    out_ << "                          size_t _bl = _nn_lo, _bh = _nn_hi;\n"
                         << "                          while (_bl < _bh) { size_t _bm = _bl + ((_bh - _bl) >> 1); if (" << ord_val("_bm") << " " << cmp_op << " _eb) _bl = _bm + 1; else _bh = _bm; }\n"
                         << "                          fhi = static_cast<int64_t>(_bl) - 1; }\n";
                }
                out_ << "                    }\n";
                emit_frame_body("                    ", "k", "peer_hi");
                out_ << "                    k = peer_hi;\n                }\n";
            } else {
                out_ << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                     << "                    size_t peer_hi = k + 1;\n";
                if (!ws.order_by.empty()) {
                    out_ << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n";
                } else {
                    out_ << "                    peer_hi = p_hi;\n";
                }
                std::string flo_e = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding)
                    ? "static_cast<int64_t>(p_lo)"
                    : (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedFollowing ? "static_cast<int64_t>(p_hi)" : "static_cast<int64_t>(k)");
                std::string fhi_e = (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing)
                    ? "static_cast<int64_t>(p_hi) - 1"
                    : (ws.frame_end.kind == FrameBoundAst::Kind::UnboundedPreceding ? "static_cast<int64_t>(p_lo) - 1" : "static_cast<int64_t>(peer_hi) - 1");
                out_ << "                    int64_t flo = " << flo_e << ";\n"
                     << "                    int64_t fhi = " << fhi_e << ";\n";
                emit_frame_body("                    ", "k", "peer_hi");
                out_ << "                    k = peer_hi;\n                }\n";
            }
        };

        if (ws.func == "ROW_NUMBER") {
            out_ << "                for (size_t k = p_lo; k < p_hi; ++k) buf[k].w" << w << " = static_cast<int64_t>(k - p_lo + 1);\n";
        } else if (ws.func == "RANK") {
            out_ << "                int64_t rnk = 1;\n"
                 << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                 << "                    if (k > p_lo && !(" << emit_order_eq("k - 1", "k") << ")) rnk = static_cast<int64_t>(k - p_lo + 1);\n"
                 << "                    buf[k].w" << w << " = rnk;\n                }\n";
        } else if (ws.func == "DENSE_RANK") {
            out_ << "                int64_t drnk = 1;\n"
                 << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                 << "                    if (k > p_lo && !(" << emit_order_eq("k - 1", "k") << ")) ++drnk;\n"
                 << "                    buf[k].w" << w << " = drnk;\n                }\n";
        } else if (ws.func == "NTILE") {
            out_ << "                int64_t pn = static_cast<int64_t>(p_hi - p_lo);\n"
                 << "                int64_t nb = " << ws.lag_offset << "LL;\n"
                 << "                int64_t base_sz = pn / nb;\n"
                 << "                int64_t rem = pn % nb;\n"
                 << "                int64_t big_lim = rem * (base_sz + 1);\n"
                 << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                 << "                    int64_t pos = static_cast<int64_t>(k - p_lo);\n"
                 << "                    buf[k].w" << w << " = (pos < big_lim) ? (pos / (base_sz + 1) + 1) : (rem + (pos - big_lim) / (base_sz > 0 ? base_sz : 1) + 1);\n"
                 << "                }\n";
        } else if (ws.func == "PERCENT_RANK") {
            out_ << "                int64_t pn = static_cast<int64_t>(p_hi - p_lo);\n"
                 << "                int64_t rnk = 1;\n"
                 << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                 << "                    if (k > p_lo && !(" << emit_order_eq("k - 1", "k") << ")) rnk = static_cast<int64_t>(k - p_lo + 1);\n"
                 << "                    buf[k].w" << w << " = (pn <= 1) ? 0.0 : (static_cast<double>(rnk - 1) / static_cast<double>(pn - 1));\n"
                 << "                }\n";
        } else if (ws.func == "CUME_DIST") {
            out_ << "                double pnd = static_cast<double>(p_hi - p_lo);\n"
                 << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                 << "                    size_t peer_hi = k + 1;\n";
            if (!ws.order_by.empty()) {
                out_ << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n";
            } else {
                out_ << "                    peer_hi = p_hi;\n";
            }
            out_ << "                    double cd = static_cast<double>(peer_hi - p_lo) / pnd;\n"
                 << "                    for (size_t j = k; j < peer_hi; ++j) buf[j].w" << w << " = cd;\n"
                 << "                    k = peer_hi;\n                }\n";
        } else if (ws.func == "FIRST_VALUE" || ws.func == "LAST_VALUE" || ws.func == "NTH_VALUE") {
            bool is_whole_part = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                  ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing);
            bool is_running_peer = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                    is_cur_peer_bound(ws.frame_end) && (!ws.has_frame || ws.is_range));
            auto emit_pick = [&](const std::string& ind, const std::string& dst_idx, const std::string& flo_s, const std::string& fhi_s) {
                std::string tgt_s;
                if (ws.func == "FIRST_VALUE") tgt_s = flo_s;
                else if (ws.func == "LAST_VALUE") tgt_s = fhi_s;
                else tgt_s = "(" + flo_s + " + " + std::to_string(ws.lag_offset - 1) + "LL)";
                out_ << ind << "int64_t _tgt = " << tgt_s << ";\n";
                if (ws.func == "NTH_VALUE" && ws.lag_offset <= 0) {
                    out_ << ind << "buf[" << dst_idx << "].wv" << w << " = 0;\n";
                } else {
                    out_ << ind << "if ((" << flo_s << ") <= (" << fhi_s << ") && _tgt >= (" << flo_s << ") && _tgt <= (" << fhi_s << ")) {\n"
                         << ind << "    buf[" << dst_idx << "].w" << w << " = buf[static_cast<size_t>(_tgt)].wa" << w << ";\n"
                         << ind << "    buf[" << dst_idx << "].wv" << w << " = " << (ws.arg->nullable ? ("buf[static_cast<size_t>(_tgt)].wav" + w) : "1") << ";\n"
                         << ind << "} else {\n"
                         << ind << "    buf[" << dst_idx << "].wv" << w << " = 0;\n"
                         << ind << "}\n";
                }
            };
            if (is_whole_part) {
                out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n";
                emit_pick("                    ", "k", "static_cast<int64_t>(p_lo)", "static_cast<int64_t>(p_hi) - 1");
                out_ << "                }\n";
            } else if (is_running_peer) {
                out_ << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                     << "                    size_t peer_hi = k + 1;\n";
                if (!ws.order_by.empty()) {
                    out_ << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n";
                } else {
                    out_ << "                    peer_hi = p_hi;\n";
                }
                out_ << "                    for (size_t j = k; j < peer_hi; ++j) {\n";
                emit_pick("                        ", "j", "static_cast<int64_t>(p_lo)", "static_cast<int64_t>(peer_hi) - 1");
                out_ << "                    }\n                    k = peer_hi;\n                }\n";
            } else if (ws.is_range) {
                emit_range_peer_loop([&](const std::string& ind, const std::string& plo_v, const std::string& phi_v) {
                    out_ << ind << "for (size_t _pj = " << plo_v << "; _pj < " << phi_v << "; ++_pj) {\n";
                    emit_pick(ind + "    ", "_pj", "flo", "fhi");
                    out_ << ind << "}\n";
                });
            } else {
                auto bound_expr = [](const FrameBoundAst& fb) -> std::string {
                    switch (fb.kind) {
                        case FrameBoundAst::Kind::UnboundedPreceding: return "static_cast<int64_t>(p_lo)";
                        case FrameBoundAst::Kind::UnboundedFollowing: return "static_cast<int64_t>(p_hi) - 1";
                        case FrameBoundAst::Kind::CurrentRow: return "static_cast<int64_t>(k)";
                        case FrameBoundAst::Kind::Preceding: return "static_cast<int64_t>(k) - " + std::to_string(fb.offset) + "LL";
                        case FrameBoundAst::Kind::Following: return "static_cast<int64_t>(k) + " + std::to_string(fb.offset) + "LL";
                    }
                    return "static_cast<int64_t>(k)";
                };
                out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                     << "                    int64_t flo = warp_max<int64_t>(static_cast<int64_t>(p_lo), " << bound_expr(ws.frame_start) << ");\n"
                     << "                    int64_t fhi = warp_min<int64_t>(static_cast<int64_t>(p_hi) - 1, " << bound_expr(ws.frame_end) << ");\n";
                emit_pick("                    ", "k", "flo", "fhi");
                out_ << "                }\n";
            }
        } else if (ws.func == "LAG" || ws.func == "LEAD") {
            int64_t off = (ws.func == "LAG") ? -ws.lag_offset : ws.lag_offset;
            out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                 << "                    int64_t tgt = static_cast<int64_t>(k) + (" << off << "LL);\n"
                 << "                    if (tgt >= static_cast<int64_t>(p_lo) && tgt < static_cast<int64_t>(p_hi)) {\n"
                 << "                        buf[k].w" << w << " = buf[static_cast<size_t>(tgt)].wa" << w << ";\n";
            if (ws.nullable) {
                if (ws.arg->nullable) out_ << "                        buf[k].wv" << w << " = buf[static_cast<size_t>(tgt)].wav" << w << ";\n";
                else out_ << "                        buf[k].wv" << w << " = 1;\n";
            }
            out_ << "                    } else {\n";
            if (ws.default_expr) {
                out_ << "                        buf[k].w" << w << " = buf[k].wd" << w << ";\n";
                if (ws.nullable) out_ << "                        buf[k].wv" << w << " = " << (ws.default_expr->nullable ? ("buf[k].wdv" + w) : "1") << ";\n";
            } else if (ws.nullable) {
                out_ << "                        buf[k].wv" << w << " = 0;\n";
            }
            out_ << "                    }\n                }\n";
        } else {
            // Window aggregate: SUM, COUNT, COUNT_STAR, AVG, MIN, MAX
            bool is_running_rows = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                    is_cur_peer_bound(ws.frame_end) && ws.has_frame && !ws.is_range);
            bool is_running_peer = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                    is_cur_peer_bound(ws.frame_end) && (!ws.has_frame || ws.is_range));
            bool is_whole_part = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                  ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing);
            auto emit_frame_agg_reduce = [&](const std::string& ind, const std::string& dst_lo, const std::string& dst_hi, bool multi_dst) {
                out_ << ind << "double psum = 0.0; __int128 pisum = 0; int64_t pcnt = 0; uint8_t phas = 0;\n";
                if (ws.func == "MIN") out_ << ind << cpp_type_name(ws.dtype) << " pmm = " << init_min_val(ws.dtype) << ";\n";
                if (ws.func == "MAX") out_ << ind << cpp_type_name(ws.dtype) << " pmm = " << init_max_val(ws.dtype) << ";\n";
                out_ << ind << "for (int64_t j = flo; j <= fhi; ++j) {\n";
                if (ws.func == "COUNT_STAR") out_ << ind << "    ++pcnt;\n";
                else {
                    if (ws.arg->nullable) out_ << ind << "    if (buf[static_cast<size_t>(j)].wav" << w << ") {\n";
                    if (ws.func == "COUNT") out_ << ind << "        ++pcnt;\n";
                    else if (ws.func == "SUM") {
                        if (is_float(ws.dtype)) out_ << ind << "        psum += double(buf[static_cast<size_t>(j)].wa" << w << "); phas = 1;\n";
                        else if (ws.dtype == WarpType::DECIMAL128) out_ << ind << "        warp_checked_add_dec128(pisum, static_cast<__int128>(buf[static_cast<size_t>(j)].wa" << w << ")); phas = 1;\n";
                        else out_ << ind << "        pisum += static_cast<__int128>(buf[static_cast<size_t>(j)].wa" << w << "); phas = 1;\n";
                    } else if (ws.func == "AVG") {
                        if (is_decimal(ws.arg->dtype)) out_ << ind << "        pisum += static_cast<__int128>(buf[static_cast<size_t>(j)].wa" << w << "); ++pcnt;\n";
                        else out_ << ind << "        psum += double(buf[static_cast<size_t>(j)].wa" << w << "); ++pcnt;\n";
                    } else if (ws.func == "MIN") out_ << ind << "        if (!phas || " << lt_expr("buf[static_cast<size_t>(j)].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[static_cast<size_t>(j)].wa" << w << "; phas = 1; }\n";
                    else if (ws.func == "MAX") out_ << ind << "        if (!phas || " << gt_expr("buf[static_cast<size_t>(j)].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[static_cast<size_t>(j)].wa" << w << "; phas = 1; }\n";
                    if (ws.arg->nullable) out_ << ind << "    }\n";
                }
                out_ << ind << "}\n";
                std::string d_ind = multi_dst ? (ind + "    ") : ind;
                std::string d_idx = multi_dst ? "_dj" : dst_lo;
                if (multi_dst) out_ << ind << "for (size_t _dj = " << dst_lo << "; _dj < " << dst_hi << "; ++_dj) {\n";
                if (ws.func == "COUNT_STAR" || ws.func == "COUNT") out_ << d_ind << "buf[" << d_idx << "].w" << w << " = pcnt;\n";
                else if (ws.func == "SUM") out_ << d_ind << "buf[" << d_idx << "].w" << w << " = " << (is_float(ws.dtype) ? "psum" : ("static_cast<" + std::string(cpp_type_name(ws.dtype)) + ">(pisum)")) << "; buf[" << d_idx << "].wv" << w << " = phas;\n";
                else if (ws.func == "AVG") {
                    if (is_decimal(ws.arg->dtype)) {
                        double p10 = std::pow(10.0, static_cast<double>(ws.arg->decimal_scale));
                        out_ << d_ind << "buf[" << d_idx << "].w" << w << " = (pcnt > 0) ? (static_cast<double>(pisum) / (double(pcnt) * " << cpp_double_lit(p10) << ")) : 0.0; buf[" << d_idx << "].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    } else {
                        out_ << d_ind << "buf[" << d_idx << "].w" << w << " = (pcnt > 0) ? (psum / double(pcnt)) : 0.0; buf[" << d_idx << "].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    }
                } else if (ws.func == "MIN" || ws.func == "MAX") out_ << d_ind << "buf[" << d_idx << "].w" << w << " = pmm; buf[" << d_idx << "].wv" << w << " = phas;\n";
                if (multi_dst) out_ << ind << "}\n";
            };
            if (is_whole_part) {
                out_ << "                int64_t flo = static_cast<int64_t>(p_lo), fhi = static_cast<int64_t>(p_hi) - 1;\n";
                emit_frame_agg_reduce("                ", "p_lo", "p_hi", true);
            } else if (is_running_rows || is_running_peer) {
                // For RANGE UNBOUNDED PRECEDING..CURRENT ROW (and SQL default), peers with identical ORDER BY get same running value!
                out_ << "                double psum = 0.0; __int128 pisum = 0; int64_t pcnt = 0; uint8_t phas = 0;\n";
                if (ws.func == "MIN") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_min_val(ws.dtype) << ";\n";
                if (ws.func == "MAX") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_max_val(ws.dtype) << ";\n";
                out_ << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                     << "                    size_t peer_hi = k + 1;\n";
                if (is_running_peer) {
                    if (!ws.order_by.empty()) out_ << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n";
                    else out_ << "                    peer_hi = p_hi;\n";
                }
                out_ << "                    for (size_t j = k; j < peer_hi; ++j) {\n";
                if (ws.func == "COUNT_STAR") out_ << "                        ++pcnt;\n";
                else {
                    if (ws.arg->nullable) out_ << "                        if (buf[j].wav" << w << ") {\n";
                    if (ws.func == "COUNT") out_ << "                            ++pcnt;\n";
                    else if (ws.func == "SUM") {
                        if (is_float(ws.dtype)) out_ << "                            psum += double(buf[j].wa" << w << "); phas = 1;\n";
                        else if (ws.dtype == WarpType::DECIMAL128) out_ << "                            warp_checked_add_dec128(pisum, static_cast<__int128>(buf[j].wa" << w << ")); phas = 1;\n";
                        else out_ << "                            pisum += static_cast<__int128>(buf[j].wa" << w << "); phas = 1;\n";
                    } else if (ws.func == "AVG") {
                        if (is_decimal(ws.arg->dtype)) out_ << "                            pisum += static_cast<__int128>(buf[j].wa" << w << "); ++pcnt;\n";
                        else out_ << "                            psum += double(buf[j].wa" << w << "); ++pcnt;\n";
                    } else if (ws.func == "MIN") out_ << "                            if (!phas || " << lt_expr("buf[j].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[j].wa" << w << "; phas = 1; }\n";
                    else if (ws.func == "MAX") out_ << "                            if (!phas || " << gt_expr("buf[j].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[j].wa" << w << "; phas = 1; }\n";
                    if (ws.arg->nullable) out_ << "                        }\n";
                }
                out_ << "                    }\n                    for (size_t j = k; j < peer_hi; ++j) {\n";
                if (ws.func == "COUNT_STAR" || ws.func == "COUNT") out_ << "                        buf[j].w" << w << " = pcnt;\n";
                else if (ws.func == "SUM") out_ << "                        buf[j].w" << w << " = " << (is_float(ws.dtype) ? "psum" : ("static_cast<" + std::string(cpp_type_name(ws.dtype)) + ">(pisum)")) << "; buf[j].wv" << w << " = phas;\n";
                else if (ws.func == "AVG") {
                    if (is_decimal(ws.arg->dtype)) {
                        double p10 = std::pow(10.0, static_cast<double>(ws.arg->decimal_scale));
                        out_ << "                        buf[j].w" << w << " = (pcnt > 0) ? (static_cast<double>(pisum) / (double(pcnt) * " << cpp_double_lit(p10) << ")) : 0.0; buf[j].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    } else {
                        out_ << "                        buf[j].w" << w << " = (pcnt > 0) ? (psum / double(pcnt)) : 0.0; buf[j].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    }
                } else if (ws.func == "MIN" || ws.func == "MAX") out_ << "                        buf[j].w" << w << " = pmm; buf[j].wv" << w << " = phas;\n";
                out_ << "                    }\n                    k = peer_hi;\n                }\n";
            } else if (ws.is_range) {
                emit_range_peer_loop([&](const std::string& ind, const std::string& plo_v, const std::string& phi_v) {
                    emit_frame_agg_reduce(ind, plo_v, phi_v, true);
                });
            } else {
                // General ROWS BETWEEN start AND end frame
                auto bound_expr = [](const FrameBoundAst& fb) -> std::string {
                    switch (fb.kind) {
                        case FrameBoundAst::Kind::UnboundedPreceding: return "static_cast<int64_t>(p_lo)";
                        case FrameBoundAst::Kind::UnboundedFollowing: return "static_cast<int64_t>(p_hi) - 1";
                        case FrameBoundAst::Kind::CurrentRow: return "static_cast<int64_t>(k)";
                        case FrameBoundAst::Kind::Preceding: return "static_cast<int64_t>(k) - " + std::to_string(fb.offset) + "LL";
                        case FrameBoundAst::Kind::Following: return "static_cast<int64_t>(k) + " + std::to_string(fb.offset) + "LL";
                    }
                    return "static_cast<int64_t>(k)";
                };
                out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                     << "                    int64_t flo = warp_max<int64_t>(static_cast<int64_t>(p_lo), " << bound_expr(ws.frame_start) << ");\n"
                     << "                    int64_t fhi = warp_min<int64_t>(static_cast<int64_t>(p_hi) - 1, " << bound_expr(ws.frame_end) << ");\n";
                emit_frame_agg_reduce("                    ", "k", "", false);
                out_ << "                }\n";
            }
        }
        out_ << "                p_lo = p_hi;\n            }\n";
    }

    // Convert WinRow -> OutputRow (pushing Top-K heap into each parallel partition when ORDER BY + small LIMIT)
    bool can_topn_push = (!p_.order_by.empty() && p_.limit.has_value() && (*p_.limit + p_.offset) > 0 &&
                          (*p_.limit + p_.offset) <= 4096 && !p_.distinct && p_.distinct_on_cols.empty());
    int64_t topk = can_topn_push ? (*p_.limit + p_.offset) : 0;
    if (can_topn_push) {
        out_ << "            auto& outv = wp_out[pid]; outv.reserve(" << topk << "ULL);\n"
             << "            OutputRowLess wcmp{};\n";
    } else {
        out_ << "            auto& outv = wp_out[pid]; outv.reserve(b_sz);\n";
    }
    out_ << "            for (size_t _bi = 0; _bi < b_sz; ++_bi) {\n"
         << "                const auto& wr = buf[_bi];\n"
         << "                int64_t i = wr.r0;\n";
    for (size_t j = 0; j < p_.joins.size(); ++j) {
        out_ << "                int64_t r_" << (j + 1) << " = wr.r" << (j + 1) << ";\n";
    }
    out_ << "                OutputRow row{};\n";
    for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
        std::vector<std::string> os;
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, "i", "st", "gk", "wr");
        for (const auto& s : os) out_ << "                " << s << "\n";
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        out_ << "                row.c" << oi << " = " << cv << ";\n";
        if (p_.outputs[oi].expr->nullable) out_ << "                row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
    }
    if (can_topn_push) {
        out_ << "                if (outv.size() < " << topk << "ULL) {\n"
             << "                    outv.push_back(row);\n"
             << "                    if (outv.size() == " << topk << "ULL) warp_make_heap(outv.begin(), outv.end(), wcmp);\n"
             << "                } else if (wcmp(row, outv.front())) {\n"
             << "                    warp_pop_heap(outv.begin(), outv.end(), wcmp); outv.back() = row; warp_push_heap(outv.begin(), outv.end(), wcmp);\n"
             << "                }\n            }\n        }\n    };\n";
    } else {
        out_ << "                outv.push_back(row);\n            }\n        }\n    };\n";
    }
    out_ << "    warp_parallel(kWParts == 1 ? 1U : nthreads, w_worker);\n";
    if (dense_win_csr) out_ << "    warp_free(dw_rows);\n";
    out_ << "    size_t total_out = 0; for (auto& v : wp_out) total_out += v.size();\n"
         << "    WarpVec<OutputRow> rows; rows.reserve(total_out);\n"
         << "    for (auto& v : wp_out) rows.insert(rows.end(), v.begin(), v.end());\n";
}

void Codegen::emit_unaggregated_scan() {
    bool fuse_topk = (!p_.order_by.empty() && p_.limit.has_value() && !p_.with_ties &&
                      (*p_.limit + p_.offset) > 0 && (*p_.limit + p_.offset) <= 4096 &&
                      !p_.distinct && p_.distinct_on_cols.empty() && !has_full_or_right_join());
    bool stream_ext_sort = (!fuse_topk && can_spill_external_sort() && !p_.distinct && !has_full_or_right_join());
    bool varlen_ext_out = stream_ext_sort && output_row_has_varlen();
    bool don_stream_ext = stream_ext_sort && !p_.distinct_on_cols.empty() && distinct_on_matches_order_prefix();
    bool sub_morsel_topk = (fuse_topk && p_.joins.empty() && probe_stream_lz4_cols_.empty() &&
                            !p_.has_unnest && !p_.witness.enabled && !is_inverted_semi() &&
                            !has_late_build_inverted() && !use_grace_spill_join());
    bool by_tid = fuse_topk || stream_ext_sort || p_.witness.enabled || is_inverted_semi() || has_late_build_inverted() || use_grace_spill_join();
    if (stream_ext_sort) {
        out_ << "    std::vector<std::string> ext_run_paths;\n"
             << "    pthread_mutex_t ext_run_mtx;\n"
             << "    ::pthread_mutex_init(&ext_run_mtx, nullptr);\n"
             << "    long ext_pid = static_cast<long>(::getpid());\n"
             << "    uint64_t ext_seq = g_spill_seq.fetch_add(1, WARP_MO_RELAXED);\n"
             << "    WarpAtomic<size_t> ext_ridx{0};\n"
             << "    WarpAtomic<size_t> ext_total_rows{0};\n"
             << "    size_t ext_run_cap = warp_max<size_t>(256ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(nthreads) * (sizeof(OutputRow) + " << (varlen_ext_out ? "96ULL" : "0ULL") << ") + 1ULL));\n"
             << "    size_t ext_run_byte_cap = warp_max<size_t>(65536ULL, (g_mem_limit / 4ULL) / (static_cast<size_t>(nthreads) + 1ULL));\n";
    }
    if (sub_morsel_topk) {
        out_ << "    struct _TkSpan { int64_t lo; int64_t hi; };\n"
             << "    WarpVec<_TkSpan> _tk_spans;\n"
             << "    constexpr int64_t _tk_step = 4096LL;\n"
             << "    for (size_t _ri = 0; _ri < active_rgs.size(); ++_ri) {\n"
             << "        int32_t _g = active_rgs[_ri];\n"
             << "        int64_t _glo = static_cast<int64_t>(_g) * rg_size;\n"
             << "        int64_t _ghi = warp_min(t_rows[0], _glo + rg_size);\n"
             << "        for (int64_t _p = _glo; _p < _ghi; _p += _tk_step) _tk_spans.push_back({_p, warp_min(_ghi, _p + _tk_step)});\n"
             << "    }\n"
             << "    unsigned _tk_nt = warp_min<unsigned>(req_threads > 0U ? req_threads : nthreads, warp_max<unsigned>(1U, static_cast<unsigned>(_tk_spans.size())));\n"
             << "    if (_tk_nt == 0U) _tk_nt = 1U;\n"
             << "    WarpVec<WarpVec<OutputRow>> rg_rows(_tk_nt);\n"
             << "    WarpAtomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        (void)tid;\n";
    } else {
        std::string rg_rows_sz = by_tid ? "nthreads" : (can_use_sub_morsel_scan() ? "_sm_total" : "active_rgs.size()");
        out_ << "    WarpVec<WarpVec<OutputRow>> rg_rows(" << rg_rows_sz << ");\n"
             << "    WarpAtomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        (void)tid;\n";
    }
    emit_hoist_worker_ptrs("        ", true);
    emit_probe_lz4_decls("        ");
    if (fuse_topk) {
        int64_t k = *p_.limit + p_.offset;
        out_ << "        auto& out_vec = rg_rows[tid];\n"
             << "        constexpr size_t _tk_k = " << k << "ULL;\n"
             << "        out_vec.reserve(_tk_k);\n"
             << "        OutputRowLess _tk_cmp{};\n";
    } else if (stream_ext_sort) {
        out_ << "        auto& out_vec = rg_rows[tid];\n"
             << "        size_t out_vec_bytes = 0;\n"
             << "        out_vec.reserve(warp_min<size_t>(ext_run_cap, 4096ULL));\n"
             << "        auto flush_ext_run = [&]() {\n"
             << "            if (out_vec.empty() || warp_has_io_error()) return;\n"
             << "            std::sort(out_vec.begin(), out_vec.end(), OutputRowLess{});\n"
             << "            std::string rp;\n"
             << "            size_t rix = ext_ridx.fetch_add(1, WARP_MO_RELAXED);\n"
             << "            int fd = warp_open_spill_file(\"sort\", ext_pid, ext_seq, rix, rp);\n"
             << "            if (fd < 0) { warp_report_io_error(\"warpdb: external sort failed to open spill run for writing\"); out_vec.clear(); out_vec_bytes = 0; return; }\n";
        if (varlen_ext_out) {
            out_ << "            bool wok = true;\n"
                 << "            { WarpSpillWriter sw(fd); for (const auto& _or : out_vec) { if (!warp_write_out_row(sw, _or)) { wok = false; break; } } if (wok && !sw.flush()) wok = false; }\n";
        } else {
            out_ << "            bool wok = warp_spill_write_all(fd, out_vec.data(), out_vec.size() * sizeof(OutputRow));\n";
        }
        out_ << "            if (::close(fd) != 0) wok = false;\n"
             << "            if (!wok) { ::unlink(rp.c_str()); warp_report_io_error(\"warpdb: external sort failed to write spill run\"); out_vec.clear(); out_vec_bytes = 0; return; }\n"
             << "            ext_total_rows.fetch_add(out_vec.size(), WARP_MO_RELAXED);\n"
             << "            ::pthread_mutex_lock(&ext_run_mtx);\n"
             << "            ext_run_paths.push_back(std::move(rp));\n"
             << "            ::pthread_mutex_unlock(&ext_run_mtx);\n"
             << "            out_vec.clear();\n"
             << "            out_vec_bytes = 0;\n"
             << "        };\n";
    }
    auto emit_out_col = [&](size_t oi, std::vector<std::string>& dst) {
        auto lzit = lazy_out_col_.find(oi);
        if (lzit != lazy_out_col_.end()) {
            int32_t ls = lzit->second.first;
            std::string rv = (ls == 0) ? "i" : ("r_" + std::to_string(ls));
            dst.push_back("row.c" + std::to_string(oi) + " = static_cast<int32_t>(" + rv + ");");
            return;
        }
        auto [ov, ook] = emit_expr(p_.outputs[oi].expr, dst);
        std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING || is_nested(p_.outputs[oi].expr->dtype))
            ? ov
            : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
        dst.push_back("row.c" + std::to_string(oi) + " = " + cv + ";");
        if (p_.outputs[oi].expr->nullable) dst.push_back("row.v" + std::to_string(oi) + " = (" + ook + ") ? 1 : 0;");
    };
    std::vector<std::string> body;
    body.push_back("OutputRow row{};");
    if (fuse_topk && p_.order_by.size() == 1 && !lazy_out_col_.contains(static_cast<size_t>(p_.order_by[0].col_index))) {
        // Compute the single ORDER BY score/key FIRST (e.g. SIMD vec_cosine) and skip
        // materializing all remaining payload columns for the 99.9%+ rows outside Top-K.
        size_t ord_oi = static_cast<size_t>(p_.order_by[0].col_index);
        emit_out_col(ord_oi, body);
        body.push_back("if (out_vec.size() < _tk_k || _tk_cmp(row, out_vec.front())) {");
        std::vector<std::string> rest;
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            if (oi == ord_oi) continue;
            emit_out_col(oi, rest);
        }
        for (const auto& s : rest) body.push_back("    " + s);
        body.push_back("    if (out_vec.size() < _tk_k) { out_vec.push_back(warp_move(row)); if (out_vec.size() == _tk_k) warp_make_heap(out_vec.begin(), out_vec.end(), _tk_cmp); }");
        body.push_back("    else { warp_pop_heap(out_vec.begin(), out_vec.end(), _tk_cmp); out_vec.back() = warp_move(row); warp_push_heap(out_vec.begin(), out_vec.end(), _tk_cmp); }");
        body.push_back("}");
    } else {
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            emit_out_col(oi, body);
        }
        if (fuse_topk) {
            body.push_back("if (out_vec.size() < _tk_k) { out_vec.push_back(warp_move(row)); if (out_vec.size() == _tk_k) warp_make_heap(out_vec.begin(), out_vec.end(), _tk_cmp); }");
            body.push_back("else if (_tk_cmp(row, out_vec.front())) { warp_pop_heap(out_vec.begin(), out_vec.end(), _tk_cmp); out_vec.back() = warp_move(row); warp_push_heap(out_vec.begin(), out_vec.end(), _tk_cmp); }");
        } else if (stream_ext_sort) {
            if (varlen_ext_out) {
                std::string badd = "sizeof(OutputRow)";
                for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
                    if (lazy_out_col_.contains(oi)) continue;
                    if (is_gs_backed(p_.outputs[oi].expr->dtype)) badd += " + static_cast<size_t>(row.c" + std::to_string(oi) + ".len)";
                }
                body.push_back("out_vec_bytes += " + badd + ";");
                body.push_back("out_vec.push_back(warp_move(row));");
                body.push_back("if (out_vec.size() >= ext_run_cap || out_vec_bytes >= ext_run_byte_cap) flush_ext_run();");
            } else {
                body.push_back("out_vec.push_back(warp_move(row));");
                body.push_back("if (out_vec.size() >= ext_run_cap) flush_ext_run();");
            }
        } else {
            body.push_back("out_vec.push_back(warp_move(row));");
        }
    }
    if (sub_morsel_topk) {
        out_ << "        const size_t _sp_n = _tk_spans.size();\n"
             << "        for (;;) {\n"
             << "            if (WARP_CANCELLED()) break;\n"
             << "            size_t _sp_i = next_rg.fetch_add(1, WARP_MO_RELAXED);\n"
             << "            if (_sp_i >= _sp_n) break;\n"
             << "            int64_t lo = _tk_spans[_sp_i].lo;\n"
             << "            int64_t hi = _tk_spans[_sp_i].hi;\n"
             << "            for (int64_t i = lo; i < hi; ++i) {\n";
        emit_probe_pipeline(body, "                ");
        out_ << "            }\n"
             << "        }\n"
             << "    };\n"
             << "    warp_parallel(_tk_nt, worker);\n";
    } else {
        emit_morsel_scan(body, !fuse_topk && !stream_ext_sort);
        out_ << "    };\n";
        emit_thread_launch();
    }
    if (stream_ext_sort) {
        out_ << "    ::pthread_mutex_destroy(&ext_run_mtx);\n"
             << "    WarpVec<OutputRow> rows;\n"
             << "    if (!ext_run_paths.empty()) {\n"
             << "        size_t next_ext_idx = ext_ridx.load(WARP_MO_RELAXED);\n"
             << "        for (auto& v : rg_rows) {\n"
             << "            if (!v.empty() && !warp_has_io_error() && !WARP_CANCELLED()) {\n"
             << "                std::sort(v.begin(), v.end(), OutputRowLess{});\n"
             << "                std::string rp;\n"
             << "                int fd = warp_open_spill_file(\"sort\", ext_pid, ext_seq, next_ext_idx++, rp);\n"
             << "                if (fd < 0) { warp_report_io_error(\"warpdb: external sort failed to open spill run for writing\"); }\n"
             << "                else {\n";
        if (varlen_ext_out) {
            out_ << "                    bool wok = true;\n"
                 << "                    { WarpSpillWriter sw(fd); for (const auto& _or : v) { if (!warp_write_out_row(sw, _or)) { wok = false; break; } } if (wok && !sw.flush()) wok = false; }\n";
        } else {
            out_ << "                    bool wok = warp_spill_write_all(fd, v.data(), v.size() * sizeof(OutputRow));\n";
        }
        out_ << "                    if (::close(fd) != 0) wok = false;\n"
             << "                    if (!wok) { ::unlink(rp.c_str()); warp_report_io_error(\"warpdb: external sort failed to write spill run\"); }\n"
             << "                    else { ext_total_rows.fetch_add(v.size(), WARP_MO_RELAXED); ext_run_paths.push_back(std::move(rp)); }\n"
             << "                }\n"
             << "            }\n"
             << "            WarpVec<OutputRow>().swap(v);\n"
             << "        }\n"
             << "        if (warp_has_io_error() || WARP_CANCELLED()) {\n"
             << "            for (const auto& rp : ext_run_paths) ::unlink(rp.c_str());\n"
             << "        } else {\n"
             << "            size_t ext_max_keep = " << ((p_.limit.has_value() && !p_.with_ties && (p_.distinct_on_cols.empty() || don_stream_ext)) ? (std::to_string(*p_.limit + p_.offset) + "ULL") : "ext_total_rows.load(WARP_MO_RELAXED)") << ";\n"
             << "            (void)warp_merge_ext_runs(ext_run_paths, rows, ext_pid, ext_seq, next_ext_idx, ext_max_keep);\n"
             << "        }\n"
             << "    } else {\n"
             << "        size_t total_out = 0; for (auto& v : rg_rows) total_out += v.size();\n"
             << "        rows.reserve(total_out);\n"
             << "        for (auto& v : rg_rows) { for (auto& _r : v) rows.push_back(warp_move(_r)); WarpVec<OutputRow>().swap(v); }\n"
             << "    }\n";
    } else {
        out_ << "    size_t total_out = 0; for (auto& v : rg_rows) total_out += v.size();\n"
             << "    WarpVec<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& v : rg_rows) for (auto& _r : v) rows.push_back(warp_move(_r));\n";
    }
    if (has_full_or_right_join()) {
        out_ << "    { auto& out_vec = rows;\n";
        emit_unmatched_outer_joins(body, "    ");
        out_ << "    }\n";
    }
}

}  // namespace warpdb::codegen_detail
