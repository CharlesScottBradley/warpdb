"""Zero-FFI inline C++23 UDF registration and SQL `CREATE FUNCTION ... LANGUAGE CPP` parser."""

from __future__ import annotations

import hashlib
import re
from dataclasses import dataclass
from typing import Dict, Optional, Sequence, Tuple

from .types import WarpType, sql_type_to_warp

_CREATE_FN_RE = re.compile(
    r"^\s*CREATE\s+(?:OR\s+REPLACE\s+)?FUNCTION\s+([A-Za-z_][A-Za-z0-9_]*)\s*"
    r"\(([^)]*)\)\s*RETURNS\s+([A-Za-z0-9_ ]+?)\s+LANGUAGE\s+CPP\s+AS\s+\$\$(.*?)\$\$\s*;?\s*$",
    re.IGNORECASE | re.DOTALL,
)


@dataclass(frozen=True)
class CppUdfSpec:
    name: str
    arg_names: Tuple[str, ...]
    arg_types: Tuple[WarpType, ...]
    ret_type: WarpType
    body: str
    helpers: str = ""

    @property
    def cpp_fn_name(self) -> str:
        return f"warp_udf_{self.name.lower()}"

    def content_hash(self) -> str:
        h = hashlib.sha256()
        h.update(self.name.lower().encode("utf-8"))
        for an, at in zip(self.arg_names, self.arg_types):
            h.update(f"|{an}:{at.value}".encode("utf-8"))
        h.update(f"->{self.ret_type.value}|".encode("utf-8"))
        h.update(self.helpers.encode("utf-8"))
        h.update(b"|")
        h.update(self.body.encode("utf-8"))
        return h.hexdigest()[:16]

    def emit_cpp(self) -> str:
        params = ", ".join(f"{t.cpp_type} {n}" for n, t in zip(self.arg_names, self.arg_types))
        parts = []
        if self.helpers.strip():
            parts.append(self.helpers.strip())
        parts.append(
            f"[[gnu::always_inline]] static inline {self.ret_type.cpp_type} {self.cpp_fn_name}({params}) {{\n"
            f"{self.body}\n"
            f"}}"
        )
        return "\n".join(parts)


def try_parse_create_cpp_function(sql: str) -> Optional[CppUdfSpec]:
    """Parse `CREATE [OR REPLACE] FUNCTION name(a DOUBLE, ...) RETURNS DOUBLE LANGUAGE CPP AS $$ ... $$;`."""
    m = _CREATE_FN_RE.match(sql)
    if not m:
        return None
    fn_name = m.group(1).strip()
    args_raw = m.group(2).strip()
    ret_raw = m.group(3).strip()
    body = m.group(4).strip()

    arg_names = []
    arg_types = []
    if args_raw:
        for item in args_raw.split(","):
            toks = item.strip().split()
            if len(toks) < 2:
                raise ValueError(f"Invalid UDF parameter specification: {item!r}")
            arg_names.append(toks[0])
            arg_types.append(sql_type_to_warp(" ".join(toks[1:])))

    ret_type = sql_type_to_warp(ret_raw)
    return CppUdfSpec(
        name=fn_name,
        arg_names=tuple(arg_names),
        arg_types=tuple(arg_types),
        ret_type=ret_type,
        body=body,
    )


def make_udf_spec(
    name: str,
    args: Sequence[Tuple[str, str | WarpType]],
    ret_type: str | WarpType,
    body: str,
    *,
    helpers: str = "",
) -> CppUdfSpec:
    anames = tuple(a[0] for a in args)
    atypes = tuple(a[1] if isinstance(a[1], WarpType) else sql_type_to_warp(a[1]) for a in args)
    rtype = ret_type if isinstance(ret_type, WarpType) else sql_type_to_warp(ret_type)
    return CppUdfSpec(
        name=name.strip(),
        arg_names=anames,
        arg_types=atypes,
        ret_type=rtype,
        body=body.strip(),
        helpers=helpers.strip(),
    )
