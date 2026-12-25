"""Compatibility codegen shim delegating directly to native C++23 `libwarpdb`."""

from __future__ import annotations

from typing import Any


def generate_query_cpp(plan: Any, *, bake_table_paths: bool = False) -> str:
    if hasattr(plan, "_con") and plan._con is not None and hasattr(plan, "sql"):
        return plan._con.generate_cpp(plan.sql, bake_table_paths=bake_table_paths)
    raise TypeError("generate_query_cpp requires a PlanSummary produced by a native WarpDB Connection")
