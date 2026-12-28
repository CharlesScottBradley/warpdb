//! Raw C ABI bindings to `libwarpdb` and the Arrow C Data Interface.

#![allow(non_camel_case_types)]

use std::ffi::{c_char, c_void};

#[repr(C)]
pub struct ArrowSchema {
    pub format: *const c_char,
    pub name: *const c_char,
    pub metadata: *const c_char,
    pub flags: i64,
    pub n_children: i64,
    pub children: *mut *mut ArrowSchema,
    pub dictionary: *mut ArrowSchema,
    pub release: Option<unsafe extern "C" fn(*mut ArrowSchema)>,
    pub private_data: *mut c_void,
}

impl Default for ArrowSchema {
    fn default() -> Self {
        Self {
            format: std::ptr::null(),
            name: std::ptr::null(),
            metadata: std::ptr::null(),
            flags: 0,
            n_children: 0,
            children: std::ptr::null_mut(),
            dictionary: std::ptr::null_mut(),
            release: None,
            private_data: std::ptr::null_mut(),
        }
    }
}

impl Drop for ArrowSchema {
    fn drop(&mut self) {
        if let Some(rel) = self.release {
            unsafe { rel(self as *mut ArrowSchema) };
        }
    }
}

#[repr(C)]
pub struct ArrowArray {
    pub length: i64,
    pub null_count: i64,
    pub offset: i64,
    pub n_buffers: i64,
    pub n_children: i64,
    pub buffers: *mut *const c_void,
    pub children: *mut *mut ArrowArray,
    pub dictionary: *mut ArrowArray,
    pub release: Option<unsafe extern "C" fn(*mut ArrowArray)>,
    pub private_data: *mut c_void,
}

impl Default for ArrowArray {
    fn default() -> Self {
        Self {
            length: 0,
            null_count: 0,
            offset: 0,
            n_buffers: 0,
            n_children: 0,
            buffers: std::ptr::null_mut(),
            children: std::ptr::null_mut(),
            dictionary: std::ptr::null_mut(),
            release: None,
            private_data: std::ptr::null_mut(),
        }
    }
}

impl Drop for ArrowArray {
    fn drop(&mut self) {
        if let Some(rel) = self.release {
            unsafe { rel(self as *mut ArrowArray) };
        }
    }
}

#[repr(C)]
pub struct warpdb_session_t {
    _private: [u8; 0],
}

#[repr(C)]
pub struct warpdb_result_t {
    _private: [u8; 0],
}

extern "C" {
    pub fn warpdb_open(
        db_dir: *const c_char,
        backend: *const c_char,
        cache_dir: *const c_char,
        threads: i32,
        persistent_workers: i32,
    ) -> *mut warpdb_session_t;

    pub fn warpdb_close(sess: *mut warpdb_session_t);
    pub fn warpdb_cancel(sess: *mut warpdb_session_t) -> i32;
    pub fn warpdb_set_udf_policy(sess: *mut warpdb_session_t, policy: *const c_char) -> i32;
    pub fn warpdb_set_allow_local_io(sess: *mut warpdb_session_t, allow: i32) -> i32;
    pub fn warpdb_get_allow_local_io(sess: *mut warpdb_session_t) -> i32;
    pub fn warpdb_default_backend(sess: *mut warpdb_session_t) -> *const c_char;

    pub fn warpdb_register_table(
        sess: *mut warpdb_session_t,
        name: *const c_char,
        dir_path: *const c_char,
    ) -> i32;

    pub fn warpdb_register_arrow(
        sess: *mut warpdb_session_t,
        name: *const c_char,
        schema: *mut ArrowSchema,
        array: *mut ArrowArray,
    ) -> i32;

    pub fn warpdb_register_udf(
        sess: *mut warpdb_session_t,
        name: *const c_char,
        args_json: *const c_char,
        ret_type: *const c_char,
        body: *const c_char,
        helpers: *const c_char,
    ) -> i32;

    pub fn warpdb_execute(
        sess: *mut warpdb_session_t,
        sql: *const c_char,
        options_json: *const c_char,
    ) -> *mut warpdb_result_t;

    pub fn warpdb_result_export_arrow(
        res: *mut warpdb_result_t,
        out_schema: *mut ArrowSchema,
        out_array: *mut ArrowArray,
    ) -> i32;

    pub fn warpdb_result_stats_json(res: *mut warpdb_result_t) -> *const c_char;
    pub fn warpdb_result_num_rows(res: *mut warpdb_result_t) -> i64;
    pub fn warpdb_result_free(res: *mut warpdb_result_t);
    pub fn warpdb_last_error() -> *const c_char;
}
