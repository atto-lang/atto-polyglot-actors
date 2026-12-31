// Compiles the native core (src/*.c) into a static library with the system
// C compiler. No build-dependencies: set CC to override the compiler, or
// ATTO_ACTOR_LIB_DIR to link a prebuilt libatto_actor instead.
use std::{env, path::PathBuf, process::Command};

fn main() {
    let root = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap()).join("../..");
    // Compiled Atto actors need dlopen, so that part is Unix only.
    let unix = env::var_os("CARGO_CFG_UNIX").is_some();
    let sources: &[&str] = if unix { &["actor", "native_image"] } else { &["actor"] };
    for file in ["actor.c", "native_image.c", "include/atto/actor.h", "include/atto/native_image.h"] {
        println!("cargo:rerun-if-changed={}", root.join("src").join(file).display());
    }
    println!("cargo:rerun-if-env-changed=ATTO_ACTOR_LIB_DIR");

    if let Ok(dir) = env::var("ATTO_ACTOR_LIB_DIR") {
        println!("cargo:rustc-link-search=native={dir}");
        println!("cargo:rustc-link-lib=atto_actor");
        return;
    }
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let cc = env::var("CC").unwrap_or_else(|_| "cc".into());
    let mut objects = Vec::new();
    for name in sources {
        let obj = out.join(format!("{name}.o"));
        let ok = Command::new(&cc)
            .args(["-std=c11", "-O2", "-fPIC", "-c"])
            .arg(format!("-I{}", root.join("src/include").display()))
            .arg(root.join(format!("src/{name}.c")))
            .arg("-o")
            .arg(&obj)
            .status()
            .expect("failed to run the C compiler")
            .success();
        assert!(ok, "compiling src/{name}.c failed");
        objects.push(obj);
    }
    let ok = Command::new("ar")
        .arg("rcs")
        .arg(out.join("libatto_actor.a"))
        .args(&objects)
        .status()
        .expect("failed to run ar")
        .success();
    assert!(ok, "ar failed");
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=atto_actor");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("macos") {
        println!("cargo:rustc-link-lib=pthread");
        println!("cargo:rustc-link-lib=dl");
    }
}
