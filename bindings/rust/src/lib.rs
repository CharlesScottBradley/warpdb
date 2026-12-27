//! Native Rust bindings for WarpDB (`libwarpdb` + Arrow C Data Interface).

pub mod ffi;

use std::ffi::{CStr, CString};
use std::fmt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};

use ffi::{ArrowArray, ArrowSchema};

fn json_escape_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

#[derive(Debug, Clone)]
pub struct WarpError(pub String);

impl fmt::Display for WarpError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.0)
    }
}

impl std::error::Error for WarpError {}

fn last_error_str() -> String {
    unsafe {
        let p = ffi::warpdb_last_error();
        if p.is_null() {
            "unknown warpdb error".to_string()
        } else {
            CStr::from_ptr(p).to_string_lossy().into_owned()
        }
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum Value {
    Null,
    Bool(bool),
    Int64(i64),
    Float64(f64),
    String(String),
    List(Vec<Value>),
    Struct(Vec<(String, Value)>),
    Map(Vec<(Value, Value)>),
}

#[derive(Debug, Clone, Default)]
pub struct OpenOptions {
    pub db_dir: Option<PathBuf>,
    pub backend: Option<String>,
    pub cache_dir: Option<PathBuf>,
    pub threads: i32,
    pub persistent_workers: bool,
    pub udf_policy: Option<String>,
}

impl OpenOptions {
    pub fn new() -> Self {
        Self {
            persistent_workers: true,
            ..Default::default()
        }
    }
}

/// Thread-safe handle that can cancel an in-flight query on its `Connection`.
#[derive(Clone)]
pub struct CancelHandle {
    sess: Arc<Mutex<*mut ffi::warpdb_session_t>>,
}

unsafe impl Send for CancelHandle {}
unsafe impl Sync for CancelHandle {}

impl CancelHandle {
    pub fn cancel(&self) {
        if let Ok(guard) = self.sess.lock() {
            let p = *guard;
            if !p.is_null() {
                unsafe {
                    let _ = ffi::warpdb_cancel(p);
                }
            }
        }
    }
}

pub struct Connection {
    sess: *mut ffi::warpdb_session_t,
    cancel_slot: Arc<Mutex<*mut ffi::warpdb_session_t>>,
}

unsafe impl Send for Connection {}

impl Connection {
    pub fn open_in_memory() -> Result<Self, WarpError> {
        Self::open_with_options(OpenOptions::new())
    }

    pub fn open<P: AsRef<Path>>(db_dir: P) -> Result<Self, WarpError> {
        let mut opts = OpenOptions::new();
        opts.db_dir = Some(db_dir.as_ref().to_path_buf());
        Self::open_with_options(opts)
    }

    pub fn open_with_options(opts: OpenOptions) -> Result<Self, WarpError> {
        let db_str = match opts.db_dir {
            Some(ref d) => {
                std::fs::create_dir_all(d).map_err(|e| WarpError(e.to_string()))?;
                d.to_string_lossy().into_owned()
            }
            None => String::new(),
        };
        let cache_str = match opts.cache_dir {
            Some(ref c) => {
                std::fs::create_dir_all(c).map_err(|e| WarpError(e.to_string()))?;
                c.to_string_lossy().into_owned()
            }
            None => String::new(),
        };

        let c_db = CString::new(db_str).map_err(|e| WarpError(e.to_string()))?;
        let c_backend = CString::new(opts.backend.as_deref().unwrap_or(""))
            .map_err(|e| WarpError(e.to_string()))?;
        let c_cache = CString::new(cache_str).map_err(|e| WarpError(e.to_string()))?;

        let sess = unsafe {
            ffi::warpdb_open(
                c_db.as_ptr(),
                c_backend.as_ptr(),
                c_cache.as_ptr(),
                opts.threads,
                if opts.persistent_workers { 1 } else { 0 },
            )
        };
        if sess.is_null() {
            return Err(WarpError(last_error_str()));
        }
        if let Some(pol) = opts.udf_policy {
            let c_pol = CString::new(pol).map_err(|e| WarpError(e.to_string()))?;
            let rc = unsafe { ffi::warpdb_set_udf_policy(sess, c_pol.as_ptr()) };
            if rc != 0 {
                unsafe { ffi::warpdb_close(sess) };
                return Err(WarpError(last_error_str()));
            }
        }
        Ok(Self {
            sess,
            cancel_slot: Arc::new(Mutex::new(sess)),
        })
    }

    pub fn cancel_handle(&self) -> CancelHandle {
        CancelHandle {
            sess: Arc::clone(&self.cancel_slot),
        }
    }

    pub fn default_backend(&self) -> String {
        unsafe {
            let p = ffi::warpdb_default_backend(self.sess);
            if p.is_null() {
                "ftlc".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        }
    }

    pub fn register_table<P: AsRef<Path>>(&self, name: &str, dir_path: P) -> Result<(), WarpError> {
        let c_name = CString::new(name).map_err(|e| WarpError(e.to_string()))?;
        let c_dir = CString::new(dir_path.as_ref().to_string_lossy().as_ref())
            .map_err(|e| WarpError(e.to_string()))?;
        let rc = unsafe { ffi::warpdb_register_table(self.sess, c_name.as_ptr(), c_dir.as_ptr()) };
        if rc != 0 {
            return Err(WarpError(last_error_str()));
        }
        Ok(())
    }

    /// Zero-copy Arrow C Data Interface table registration.
    ///
    /// # Safety
    /// `schema` and `array` must be valid Arrow C Data Interface struct pointers.
    pub unsafe fn register_arrow_raw(
        &self,
        name: &str,
        schema: *mut ArrowSchema,
        array: *mut ArrowArray,
    ) -> Result<(), WarpError> {
        let c_name = CString::new(name).map_err(|e| WarpError(e.to_string()))?;
        let rc = ffi::warpdb_register_arrow(self.sess, c_name.as_ptr(), schema, array);
        if rc != 0 {
            return Err(WarpError(last_error_str()));
        }
        Ok(())
    }

    pub fn register_cpp_udf(
        &self,
        name: &str,
        args: &[(&str, &str)],
        ret_type: &str,
        body: &str,
        helpers: &str,
    ) -> Result<(), WarpError> {
        let mut args_json = String::from("[");
        for (i, (an, at)) in args.iter().enumerate() {
            if i > 0 {
                args_json.push(',');
            }
            args_json.push('[');
            args_json.push_str(&json_escape_str(an));
            args_json.push(',');
            args_json.push_str(&json_escape_str(at));
            args_json.push(']');
        }
        args_json.push(']');
        let c_name = CString::new(name).map_err(|e| WarpError(e.to_string()))?;
        let c_args = CString::new(args_json).map_err(|e| WarpError(e.to_string()))?;
        let c_ret = CString::new(ret_type).map_err(|e| WarpError(e.to_string()))?;
        let c_body = CString::new(body).map_err(|e| WarpError(e.to_string()))?;
        let c_help = CString::new(helpers).map_err(|e| WarpError(e.to_string()))?;
        let rc = unsafe {
            ffi::warpdb_register_udf(
                self.sess,
                c_name.as_ptr(),
                c_args.as_ptr(),
                c_ret.as_ptr(),
                c_body.as_ptr(),
                c_help.as_ptr(),
            )
        };
        if rc != 0 {
            return Err(WarpError(last_error_str()));
        }
        Ok(())
    }

    pub fn cancel(&self) {
        unsafe {
            let _ = ffi::warpdb_cancel(self.sess);
        }
    }

    pub fn execute(&self, sql: &str) -> Result<QueryResult, WarpError> {
        self.execute_with_options_json(sql, "{}")
    }

    pub fn execute_with_options_json(
        &self,
        sql: &str,
        options_json: &str,
    ) -> Result<QueryResult, WarpError> {
        let c_sql = CString::new(sql).map_err(|e| WarpError(e.to_string()))?;
        let c_opts = CString::new(options_json).map_err(|e| WarpError(e.to_string()))?;
        let raw = unsafe { ffi::warpdb_execute(self.sess, c_sql.as_ptr(), c_opts.as_ptr()) };
        if raw.is_null() {
            return Err(WarpError(last_error_str()));
        }
        let num_rows = unsafe { ffi::warpdb_result_num_rows(raw) };
        let stats_json = unsafe {
            let p = ffi::warpdb_result_stats_json(raw);
            if p.is_null() {
                "{}".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        };
        let mut schema = ArrowSchema::default();
        let mut array = ArrowArray::default();
        let rc = unsafe { ffi::warpdb_result_export_arrow(raw, &mut schema, &mut array) };
        unsafe { ffi::warpdb_result_free(raw) };
        if rc != 0 {
            return Err(WarpError(last_error_str()));
        }
        Ok(QueryResult {
            num_rows,
            stats_json,
            schema,
            array,
        })
    }
}

impl Drop for Connection {
    fn drop(&mut self) {
        if let Ok(mut guard) = self.cancel_slot.lock() {
            *guard = std::ptr::null_mut();
        }
        if !self.sess.is_null() {
            unsafe { ffi::warpdb_close(self.sess) };
            self.sess = std::ptr::null_mut();
        }
    }
}

pub struct QueryResult {
    num_rows: i64,
    stats_json: String,
    schema: ArrowSchema,
    array: ArrowArray,
}

impl QueryResult {
    pub fn num_rows(&self) -> usize {
        self.num_rows.max(0) as usize
    }

    pub fn num_columns(&self) -> usize {
        self.schema.n_children.max(0) as usize
    }

    pub fn stats_json(&self) -> &str {
        &self.stats_json
    }

    pub fn column_names(&self) -> Vec<String> {
        let nc = self.num_columns();
        let mut out = Vec::with_capacity(nc);
        for c in 0..nc {
            unsafe {
                let cs = *self.schema.children.add(c);
                if cs.is_null() || (*cs).name.is_null() {
                    out.push(format!("col_{}", c));
                } else {
                    out.push(CStr::from_ptr((*cs).name).to_string_lossy().into_owned());
                }
            }
        }
        out
    }

    /// Consume this result and return raw Arrow C Data Interface structs for zero-copy `arrow-rs` handoff.
    pub fn into_arrow_c(self) -> (ArrowSchema, ArrowArray) {
        (self.schema, self.array)
    }

    pub fn rows(&self) -> Vec<Vec<Value>> {
        let nr = self.num_rows();
        let nc = self.num_columns();
        let mut out = Vec::with_capacity(nr);
        for r in 0..nr {
            let mut row = Vec::with_capacity(nc);
            for c in 0..nc {
                unsafe {
                    let cs = *self.schema.children.add(c);
                    let ca = *self.array.children.add(c);
                    row.push(decode_arrow_cell(cs, ca, r as i64));
                }
            }
            out.push(row);
        }
        out
    }
}

unsafe fn is_valid_at(arr: *const ArrowArray, idx: i64) -> bool {
    if arr.is_null() || (*arr).buffers.is_null() || (*arr).n_buffers == 0 {
        return true;
    }
    let bm = *(*arr).buffers.add(0) as *const u8;
    if bm.is_null() {
        return true;
    }
    let b = *bm.add((idx >> 3) as usize);
    ((b >> (idx & 7)) & 1) != 0
}

unsafe fn decode_arrow_cell(schema: *const ArrowSchema, arr: *const ArrowArray, row: i64) -> Value {
    if schema.is_null() || arr.is_null() {
        return Value::Null;
    }
    let idx = row + (*arr).offset;
    if !is_valid_at(arr, idx) {
        return Value::Null;
    }
    let fmt = if (*schema).format.is_null() {
        ""
    } else {
        CStr::from_ptr((*schema).format).to_str().unwrap_or("")
    };
    match fmt {
        "b" => {
            let p = *(*arr).buffers.add(1) as *const u8;
            let b = *p.add((idx >> 3) as usize);
            Value::Bool(((b >> (idx & 7)) & 1) != 0)
        }
        "i" | "tdD" => {
            let p = *(*arr).buffers.add(1) as *const i32;
            Value::Int64(*p.add(idx as usize) as i64)
        }
        "l" | "ttu" => {
            let p = *(*arr).buffers.add(1) as *const i64;
            Value::Int64(*p.add(idx as usize))
        }
        "f" => {
            let p = *(*arr).buffers.add(1) as *const f32;
            Value::Float64(*p.add(idx as usize) as f64)
        }
        "g" => {
            let p = *(*arr).buffers.add(1) as *const f64;
            Value::Float64(*p.add(idx as usize))
        }
        "u" => {
            let offs = *(*arr).buffers.add(1) as *const i32;
            let chars = *(*arr).buffers.add(2) as *const u8;
            let a = *offs.add(idx as usize) as usize;
            let b = *offs.add((idx + 1) as usize) as usize;
            let n = b.saturating_sub(a);
            if n == 0 || chars.is_null() {
                Value::String(String::new())
            } else {
                let slice = std::slice::from_raw_parts(chars.add(a), n);
                Value::String(String::from_utf8_lossy(slice).into_owned())
            }
        }
        "U" => {
            let offs = *(*arr).buffers.add(1) as *const i64;
            let chars = *(*arr).buffers.add(2) as *const u8;
            let a = *offs.add(idx as usize) as usize;
            let b = *offs.add((idx + 1) as usize) as usize;
            let n = b.saturating_sub(a);
            if n == 0 || chars.is_null() {
                Value::String(String::new())
            } else {
                let slice = std::slice::from_raw_parts(chars.add(a), n);
                Value::String(String::from_utf8_lossy(slice).into_owned())
            }
        }
        "+l" => {
            let offs = *(*arr).buffers.add(1) as *const i32;
            let a = *offs.add(idx as usize);
            let b = *offs.add((idx + 1) as usize);
            let cs = *(*schema).children.add(0);
            let ca = *(*arr).children.add(0);
            let mut items = Vec::with_capacity((b - a).max(0) as usize);
            for k in a..b {
                items.push(decode_arrow_cell(cs, ca, k as i64));
            }
            Value::List(items)
        }
        "+s" => {
            let nf = (*schema).n_children.max(0) as usize;
            let mut fields = Vec::with_capacity(nf);
            for f in 0..nf {
                let fs = *(*schema).children.add(f);
                let fa = *(*arr).children.add(f);
                let fname = if (*fs).name.is_null() {
                    format!("f{}", f)
                } else {
                    CStr::from_ptr((*fs).name).to_string_lossy().into_owned()
                };
                fields.push((fname, decode_arrow_cell(fs, fa, idx)));
            }
            Value::Struct(fields)
        }
        "+m" => {
            let offs = *(*arr).buffers.add(1) as *const i32;
            let a = *offs.add(idx as usize);
            let b = *offs.add((idx + 1) as usize);
            let es = *(*schema).children.add(0);
            let ea = *(*arr).children.add(0);
            let ks = *(*es).children.add(0);
            let vs = *(*es).children.add(1);
            let ka = *(*ea).children.add(0);
            let va = *(*ea).children.add(1);
            let mut pairs = Vec::with_capacity((b - a).max(0) as usize);
            for k in a..b {
                pairs.push((
                    decode_arrow_cell(ks, ka, k as i64),
                    decode_arrow_cell(vs, va, k as i64),
                ));
            }
            Value::Map(pairs)
        }
        s if s.starts_with("tsu:") => {
            let p = *(*arr).buffers.add(1) as *const i64;
            Value::Int64(*p.add(idx as usize))
        }
        s if s.starts_with("d:") => {
            let parts: Vec<&str> = s[2..].split(',').collect();
            let scale: i32 = parts.get(1).and_then(|x| x.parse().ok()).unwrap_or(0);
            let p = *(*arr).buffers.add(1) as *const i128;
            let raw = *p.add(idx as usize);
            Value::Float64((raw as f64) / 10f64.powi(scale))
        }
        _ => Value::Null,
    }
}
