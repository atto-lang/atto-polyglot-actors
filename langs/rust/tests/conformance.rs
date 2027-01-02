//! Conformance scenario for the Rust binding (mirrors src/tests/test_core.c).
use atto_actors::*;
use std::sync::{Arc, Mutex};

fn counter_proto() -> Protocol {
    Protocol::new().unwrap()
        .receives("Inc", "i64").unwrap().receives("Get", "unit").unwrap().receives("Boom", "unit").unwrap()
        .sends("Value", "i64").unwrap().state(1).unwrap().field("count", "i64", 0).unwrap()
}

fn counter(t: &mut Turn) -> std::result::Result<(), Box<dyn std::error::Error>> {
    match t.ty.as_str() {
        "Inc" => { let v = t.get_i64("count")? + t.value()?.as_i64().unwrap(); t.set_i64("count", v)?; }
        "Get" => { let v = t.get_i64("count")?; t.reply("Value", Value::I64(v))?; }
        "Boom" => { t.reply("Value", Value::I64(-1))?; panic!("guest bug"); }
        _ => {}
    }
    Ok(())
}

fn i64_of(m: &Message) -> i64 { i64::from_le_bytes(m.payload.clone().try_into().unwrap()) }

#[test]
fn roundtrip_and_isolation() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    let b = rt.spawn("b", counter_proto(), 65536, counter).unwrap();
    rt.send(a, "Inc", Value::I64(40)).unwrap();
    rt.send(a, "Inc", Value::I64(2)).unwrap();
    rt.send(b, "Inc", Value::I64(1000)).unwrap();
    rt.send(a, "Get", Value::Unit).unwrap();
    rt.send(b, "Get", Value::Unit).unwrap();
    assert_eq!(rt.run().unwrap(), 5);
    let mut got = std::collections::HashMap::new();
    while let Some(m) = rt.recv().unwrap() { got.insert(m.sender, i64_of(&m)); }
    assert_eq!(got, [(a, 42), (b, 1000)].into_iter().collect());
}

#[test]
fn neutral_type_contract() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    assert_eq!(rt.send_raw(a, "Nope", &[]).unwrap_err().status, status::PROTOCOL);
    assert_eq!(rt.send_raw(a, "Inc", &[1, 2]).unwrap_err().status, status::PAYLOAD);
    let f = rt.spawn("f", Protocol::new().unwrap().receives("Flag", "bool").unwrap(), 64, |_| Ok(())).unwrap();
    assert_eq!(rt.send_raw(f, "Flag", &[2]).unwrap_err().status, status::PAYLOAD);
}

#[test]
fn panic_is_a_contained_guest_fault() {
    std::panic::set_hook(Box::new(|_| {})); // keep test output quiet
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    let before = rt.stats().unwrap().0;
    rt.send(a, "Boom", Value::Unit).unwrap();
    rt.run().unwrap();
    assert_eq!(rt.state(a).unwrap(), actor_state::FAILED);
    assert_eq!(rt.recv().unwrap(), None);
    assert_eq!(rt.stats().unwrap().0, before - 65536);
    assert_eq!(rt.controls(), vec![Control { actor: a, kind: control::FAILED, detail: status::GUEST_FAULT }]);
}

#[test]
fn admission() {
    let mut rt = Runtime::new("native", 100_000).unwrap();
    rt.spawn("a", counter_proto(), 80_000, counter).unwrap();
    assert_eq!(rt.spawn("b", counter_proto(), 80_000, counter).unwrap_err().status, status::ADMISSION);
}

#[test]
fn wake_ticket_from_thread() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let slot: Arc<Mutex<Option<Ticket>>> = Arc::default();
    let s2 = Arc::clone(&slot);
    let proto = Protocol::new().unwrap().receives("Start", "unit").unwrap().receives("Done", "i64").unwrap()
        .sends("Value", "i64").unwrap();
    let a = rt.spawn("w", proto, 4096, move |t| {
        if t.ty == "Start" { *s2.lock().unwrap() = Some(t.ticket()?); }
        else { let v = t.value()?.as_i64().unwrap(); t.send(HOST, "Value", Value::I64(v * 2))?; }
        Ok(())
    }).unwrap();
    rt.send(a, "Start", Value::Unit).unwrap();
    rt.run().unwrap();
    let ticket = slot.lock().unwrap().take().unwrap();
    let ticket = std::thread::spawn(move || { ticket.wake("Done", Value::I64(21)).unwrap(); ticket }).join().unwrap();
    assert_eq!(ticket.wake("Done", Value::I64(1)).unwrap_err().status, status::TICKET);
    rt.run().unwrap();
    assert_eq!(i64_of(&rt.recv().unwrap().unwrap()), 42);
}

#[test]
fn hot_upgrade_with_rollback() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    rt.send(a, "Inc", Value::I64(5)).unwrap();
    rt.run().unwrap();
    let v2 = || Protocol::new().unwrap().receives("Get", "unit").unwrap().sends("Value", "f64").unwrap()
        .state(2).unwrap().field("count", "i64", 0).unwrap().field("avg", "f64", 8).unwrap();
    rt.upgrade(a, v2(), |t| { t.set_i64("count", 999)?; Err("migration bug".into()) }).unwrap();
    rt.run().unwrap();
    rt.send(a, "Get", Value::Unit).unwrap();
    rt.run().unwrap();
    assert_eq!(i64_of(&rt.recv().unwrap().unwrap()), 5);
    rt.upgrade(a, v2(), |t| {
        if t.is_migration() { let c = t.get_i64("count")?; t.set_f64("avg", c as f64 / 2.0)?; }
        else { let v = t.get_f64("avg")?; t.reply("Value", Value::F64(v))?; }
        Ok(())
    }).unwrap();
    rt.run().unwrap();
    rt.send(a, "Get", Value::Unit).unwrap();
    rt.run().unwrap();
    let m = rt.recv().unwrap().unwrap();
    assert_eq!(Value::decode("f64", &m.payload).unwrap(), Value::F64(2.5));
    let kinds: Vec<i32> = rt.controls().iter().map(|c| c.kind).collect();
    assert_eq!(kinds, vec![control::ROLLED_BACK, control::UPGRADED]);
}

#[test]
fn old_mail_finishes_on_the_old_handler() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    for (ty, v) in [("Inc", Value::I64(5)), ("Get", Value::Unit), ("Inc", Value::I64(2)), ("Get", Value::Unit)] {
        rt.send(a, ty, v).unwrap();
    }
    let v2 = Protocol::new().unwrap().receives("Get", "unit").unwrap().sends("Value", "f64").unwrap()
        .state(2).unwrap().field("count", "i64", 0).unwrap().field("half", "f64", 8).unwrap();
    rt.upgrade(a, v2, |t| { // v2 cannot read Inc
        if t.is_migration() { let c = t.get_i64("count")?; t.set_f64("half", c as f64 / 2.0)?; }
        else { let v = t.get_f64("half")?; t.reply("Value", Value::F64(v))?; }
        Ok(())
    }).unwrap();
    assert_eq!(rt.send(a, "Inc", Value::I64(1)).unwrap_err().status, status::PROTOCOL);
    rt.run().unwrap();
    assert_eq!(i64_of(&rt.recv().unwrap().unwrap()), 5); // before the last Inc: old handler
    let m = rt.recv().unwrap().unwrap();
    assert_eq!(Value::decode("f64", &m.payload).unwrap(), Value::F64(3.5)); // behind it: new handler
    let kinds: Vec<i32> = rt.controls().iter().map(|c| c.kind).collect();
    assert_eq!(kinds, vec![control::UPGRADED]);
}

#[test]
fn upgrade_that_waits_too_long() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", counter_proto(), 65536, counter).unwrap();
    let v2 = || Protocol::new().unwrap().receives("Get", "unit").unwrap().sends("Value", "f64").unwrap().state(2).unwrap();
    rt.send(a, "Inc", Value::I64(5)).unwrap();
    rt.upgrade(a, v2(), |_| panic!("this upgrade was given up")).unwrap();
    rt.upgrade_limit(a, 60_000).unwrap();
    assert_eq!(rt.send(a, "Inc", Value::I64(1)).unwrap_err().status, status::PROTOCOL); // it still waits
    rt.upgrade_limit(a, 0).unwrap();
    let c: Vec<_> = rt.controls().iter().map(|c| (c.actor, c.kind, c.detail)).collect();
    assert_eq!(c, vec![(a, control::ROLLED_BACK, status::TIMEOUT)]);
    assert_eq!(rt.upgrade_limit(a, 0).unwrap_err().status, status::STATE);
    rt.send(a, "Inc", Value::I64(2)).unwrap();
    rt.send(a, "Get", Value::Unit).unwrap();
    rt.run().unwrap();
    assert_eq!(i64_of(&rt.recv().unwrap().unwrap()), 7); // no mail was lost
    rt.upgrade(a, v2(), |_| Ok(())).unwrap();
    rt.run().unwrap();
    assert_eq!(rt.controls().iter().map(|c| c.kind).collect::<Vec<_>>(), vec![control::UPGRADED]);
}

#[test]
fn old_handler_answers_what_it_was_asked() {
    let proto = |kind, version| Protocol::new().unwrap().receives("Get", "unit").unwrap().sends("Value", kind).unwrap()
        .answers("Get", "Value").unwrap().state(version).unwrap();
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("a", proto("i64", 1), 65536, |t| { t.reply("Value", Value::I64(5))?; Ok(()) }).unwrap();
    let asked = rt.ask(a, "Get", Value::Unit).unwrap();
    rt.upgrade(a, proto("f64", 2), |t| { if !t.is_migration() { t.reply("Value", Value::F64(2.5))?; } Ok(()) }).unwrap();
    assert_eq!(rt.ask(a, "Get", Value::Unit).unwrap_err().status, status::PROTOCOL); // its answer is changing
    rt.run().unwrap();
    assert_eq!(rt.poll(&asked).unwrap().unwrap().value, Value::I64(5)); // though the actor now sends f64
    assert_eq!(rt.call(a, "Get", Value::Unit).unwrap().value, Value::F64(2.5));
}

#[test]
fn actor_description() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let a = rt.spawn("counter", counter_proto(), 65536, counter).unwrap();
    let j = rt.abi_json(a).unwrap();
    assert!(j.contains("\"guest_language\":\"rust\""), "{j}");
}

// ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----

#[test]
fn echo_call_with_structured_values() {
    use std::collections::BTreeMap;
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let p = Protocol::new().unwrap().receives("Echo", "value").unwrap().receives("Ignore", "unit").unwrap()
        .sends("Echoed", "value").unwrap();
    let e = rt.spawn("echo", p, 4096, |t| {
        if t.ty == "Echo" {
            let Value::Data(d) = t.value()? else { return Err("not data".into()) };
            t.reply("Echoed", Value::Data(Data::Map(BTreeMap::from([("echoed".to_string(), d)]))))?;
        }
        Ok(())
    }).unwrap();
    let msg = Data::Map(BTreeMap::from([
        ("z".to_string(), Data::List(vec![Data::I64(1), Data::F64(2.5), Data::Str("three".into()), Data::Nil, Data::Bool(true), Data::Bytes(vec![0, 255])])),
        ("a".to_string(), Data::Actor(e)),
        ("nested".to_string(), Data::Map(BTreeMap::from([("k".to_string(), Data::Map(BTreeMap::new()))]))),
    ]));
    let r = rt.call(e, "Echo", Value::Data(msg.clone())).unwrap();
    assert_eq!(r.ty, "Echoed");
    assert_eq!(r.value, Value::Data(Data::Map(BTreeMap::from([("echoed".to_string(), msg)]))));
    assert_eq!(rt.call(e, "Ignore", Value::Unit).unwrap_err().status, status::NO_REPLY);
    assert_eq!(rt.send_raw(e, "Echo", &[7, 2, 0, 0, 0]).unwrap_err().status, status::PAYLOAD);
}

#[test]
fn lifecycle_start_and_stop() {
    let mut rt = Runtime::new("native", 64 << 20).unwrap();
    let p = Protocol::new().unwrap().receives("Get", "unit").unwrap().sends("Value", "i64").unwrap().sends("Bye", "i64").unwrap()
        .field("n", "i64", 0).unwrap().on_start("i64").unwrap().on_stop().unwrap();
    let a = rt.spawn_with_init("life", p, 4096, Value::I64(7), |t| {
        if t.is_start() { let v = t.value()?.as_i64().unwrap(); t.set_i64("n", v)?; }
        else if t.is_stop() { let n = t.get_i64("n")?; t.send(HOST, "Bye", Value::I64(n))?; }
        else { let n = t.get_i64("n")?; t.reply("Value", Value::I64(n))?; }
        Ok(())
    }).unwrap();
    assert_eq!(rt.call(a, "Get", Value::Unit).unwrap(), Reply { ty: "Value".into(), value: Value::I64(7) });
    rt.stop(a).unwrap();
    rt.run().unwrap();
    let m = rt.recv().unwrap().unwrap();
    assert_eq!((m.sender, m.ty.as_str(), i64_of(&m)), (a, "Bye", 7));
    assert_eq!(rt.state(a).unwrap(), actor_state::STOPPED);
}
