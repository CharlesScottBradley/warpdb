use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=WARPDB_LIB_DIR");
    let lib_dir = if let Ok(d) = env::var("WARPDB_LIB_DIR") {
        PathBuf::from(d)
    } else {
        let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
        manifest_dir
            .parent()
            .and_then(|p| p.parent())
            .expect("bindings/rust should live inside the warpdb repository")
            .join("build")
    };
    let lib_dir = lib_dir.canonicalize().unwrap_or(lib_dir);
    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=dylib=warpdb");
    println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
}
