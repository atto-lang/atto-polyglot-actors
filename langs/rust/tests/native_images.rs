//! Compiled Atto actors next to Rust actors, using the images `make images` builds.
#![cfg(unix)]

use atto_actors::*;
use std::{cell::RefCell, path::PathBuf, process::Command, rc::Rc, sync::Once};

fn file(name: &str) -> PathBuf {
    static BUILD: Once = Once::new();
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..");
    BUILD.call_once(|| {
        assert!(Command::new("make").args(["-s", "-C"]).arg(&root).arg("images").status().unwrap().success());
    });
    root.join("build/images").join(name)
}

fn image(name: &str) -> NativeImage {
    NativeImage::load(file(&format!("{name}.image")), "Counter", None).unwrap()
}

fn runtime() -> Runtime {
    Runtime::new("native", 64 << 20).unwrap()
}

fn counter(rt: &mut Runtime) -> ActorId {
    let o = NativeOptions { message: "Add", reply: Some("Total"), ..Default::default() };
    rt.spawn_native("counter", &image("v1"), &o).unwrap()
}

fn add(rt: &mut Runtime, id: ActorId, n: i64) -> Result<i64> {
    let r = rt.call(id, "Add", Value::I64(n))?;
    assert_eq!(r.ty, "Total");
    Ok(r.value.as_i64().unwrap())
}

#[test]
fn calls_isolation_code_swap_and_migration() {
    let mut rt = runtime();
    let (a, b) = (counter(&mut rt), counter(&mut rt));
    assert_eq!(add(&mut rt, a, 5), Ok(5));
    assert_eq!(add(&mut rt, b, 100), Ok(100));
    rt.publish(a, &image("doubles")).unwrap();
    assert_eq!(add(&mut rt, a, 5), Ok(15));
    assert_eq!(rt.publish(a, &image("renames")).unwrap_err().status, status::STATE);
    let manifest = std::fs::read_to_string(file("adds_field.manifest")).unwrap();
    rt.publish(a, &image("adds_field").describe(&manifest).unwrap()).unwrap();
    assert_eq!(add(&mut rt, a, 1), Ok(16006));
    let abi = rt.abi_json(a).unwrap();
    assert!(abi.contains("\"total\"") && abi.contains("\"seen\""), "{abi}");
    assert!(rt.controls().iter().any(|c| c.kind == control::UPGRADED));
}

#[test]
fn a_rust_actor_talks_to_a_compiled_one() {
    let mut rt = runtime();
    let native = counter(&mut rt);
    let seen = Rc::new(RefCell::new(Vec::new()));
    let log = Rc::clone(&seen);
    let p = Protocol::new().unwrap().receives("Go", "i64").unwrap().receives("Total", "i64").unwrap()
        .sends("Add", "i64").unwrap();
    let relay = rt.spawn("relay", p, 4096, move |t| {
        let v = t.value()?;
        if t.ty == "Go" { t.send(native, "Add", v)?; } else { log.borrow_mut().push(v.as_i64().unwrap()); }
        Ok(())
    }).unwrap();
    rt.send(relay, "Go", Value::I64(20)).unwrap();
    rt.send(relay, "Go", Value::I64(22)).unwrap();
    rt.run().unwrap();
    assert_eq!(*seen.borrow(), [20, 42]);
    assert_eq!(rt.publish(relay, &image("v1")).unwrap_err().status, status::NO_SUCH_ACTOR);
    let next = Protocol::new().unwrap().state(2).unwrap();
    assert_eq!(rt.upgrade(native, next, |_| Ok(())).unwrap_err().status, status::STATE);
}

#[test]
fn failures_stay_contained() {
    let mut rt = runtime();
    let (a, b) = (counter(&mut rt), counter(&mut rt));
    assert_eq!(add(&mut rt, a, -5).unwrap_err().status, status::GUEST_FAULT);
    assert_eq!(rt.state(a), Ok(actor_state::FAILED));
    assert_eq!(add(&mut rt, b, 13), Ok(13));
    rt.publish(b, &image("converts")).unwrap(); // the fixture refuses to convert 13
    assert_eq!(add(&mut rt, b, 1), Ok(14));
    assert!(rt.controls().iter().any(|c| c.kind == control::ROLLED_BACK));
    let quiet = rt.spawn_native("quiet", &image("v1"), &NativeOptions::default()).unwrap();
    assert_eq!(rt.call(quiet, "Message", Value::I64(1)).unwrap_err().status, status::NO_REPLY);
}

#[test]
fn refused_images() {
    let load = |name: &str, digest: Option<&[u8; 32]>| {
        NativeImage::load(file(name), "Counter", digest).map(drop).map_err(|e| e.status)
    };
    let hex = std::fs::read_to_string(file("v1.sha256")).unwrap();
    let digest: [u8; 32] = std::array::from_fn(|i| u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).unwrap());
    assert_eq!(load("v1.image", Some(&digest)), Ok(()));
    assert_eq!(load("doubles.image", Some(&digest)), Err(status::INVALID_ARG));
    assert_eq!(load("missing.image", None), Err(status::INVALID_ARG));
    assert_eq!(load("unstubbed.image", None), Err(status::ABI_MISMATCH));
    let manifest = std::fs::read_to_string(file("adds_field.manifest")).unwrap();
    assert_eq!(image("v1").describe(&manifest).map(drop).unwrap_err().status, status::ABI_MISMATCH);
}

#[test]
fn an_attoabi_says_whether_the_actor_replies() {
    let mut rt = runtime();
    let described = |name: &str, abi: &str| image(name).describe(&std::fs::read_to_string(file(abi)).unwrap());
    let o = NativeOptions::default();
    let a = rt.spawn_native("a", &described("adds_field", "adds_field.attoabi").unwrap(), &o).unwrap();
    let r = rt.call(a, "Message", Value::I64(1)).unwrap();
    assert_eq!((r.ty.as_str(), r.value.as_i64()), ("Reply", Some(1006)));
    let silent = described("v1", "silent.attoabi").unwrap();
    let b = rt.spawn_native("b", &silent, &o).unwrap();
    assert_eq!(rt.call(b, "Message", Value::I64(1)).unwrap_err().status, status::NO_REPLY);
    let named = NativeOptions { reply: Some("Total"), ..o };
    assert_eq!(rt.spawn_native("c", &silent, &named).unwrap_err().status, status::INVALID_ARG);
    assert_eq!(described("v1", "adds_field.attoabi").map(drop).unwrap_err().status, status::ABI_MISMATCH);
}
