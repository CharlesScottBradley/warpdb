use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=WARPDB_LIB_DIR");
    println!("cargo:rerun-if-env-changed=WARPDB_PORTABLE_RPATH");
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

    // Emit portable relative rpaths first so packaged binaries resolve sibling libwarpdb cleanly.
    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if target_os == "macos" {
        println!("cargo:rustc-link-arg=-Wl,-rpath,@loader_path");
        println!("cargo:rustc-link-arg=-Wl,-rpath,@loader_path/../lib");
    } else if target_os == "linux" || target_os == "freebsd" {
        println!("cargo:rustc-link-arg=-Wl,-rpath,$ORIGIN");
        println!("cargo:rustc-link-arg=-Wl,-rpath,$ORIGIN/../lib");
    }

    // Keep local dev/test builds working with WARPDB_LIB_DIR or repo build/ unless
    // WARPDB_PORTABLE_RPATH=1 is set to strip host build paths from distributable artifacts.
    let portable_only = env::var("WARPDB_PORTABLE_RPATH").as_deref() == Ok("1");
    if !portable_only {
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
    }
}
