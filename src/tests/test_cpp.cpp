// C++ wrapper smoke test: same counter scenario, exceptions mapped to guest faults.
#include "atto/actor.hpp"

#include <cstdio>
#include <stdexcept>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { failures++; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
    atto::Runtime rt("native");
    atto::Protocol p;
    p.receives("Inc", "i64").receives("Get", "unit").receives("Boom", "unit")
     .sends("Value", "i64").state(1).field("count", "i64", 0);

    auto counter = [](atto::Turn &t) {
        if (t.type() == "Inc") t.set_i64(0, t.get_i64(0) + atto::as_i64(t.payload()));
        else if (t.type() == "Get") t.reply("Value", atto::i64(t.get_i64(0)));
        else if (t.type() == "Boom") throw std::runtime_error("guest bug");
    };
    auto a = rt.spawn("a", p, counter);
    auto b = rt.spawn("b", p, counter);
    rt.send(a, "Inc", atto::i64(40));
    rt.send(a, "Inc", atto::i64(2));
    rt.send(b, "Boom");
    rt.send(a, "Get");
    CHECK(rt.run() == 4);

    atto::Message m;
    CHECK(rt.recv(m) && m.sender == a && m.type == "Value" && atto::as_i64(m.payload) == 42);
    CHECK(!rt.recv(m));
    CHECK(rt.state(b) == ATTO_ACTOR_FAILED);
    atto::Control c;
    CHECK(rt.control(c) && c.actor == b && c.kind == ATTO_CONTROL_FAILED && c.detail == ATTO_E_GUEST_FAULT);

    bool threw = false;
    try { rt.send(a, "Inc", atto::boolean(true)); } catch (const atto::Error &e) { threw = e.status == ATTO_E_PAYLOAD; }
    CHECK(threw);
    CHECK(rt.abi_json(a).find("\"guest_language\":\"c++\"") != std::string::npos);

    // Hot upgrade: a failed migration keeps the old handler, and old mail runs on it first.
    atto::Protocol v2;
    v2.receives("Get", "unit").sends("Value", "f64").state(2).field("count", "i64", 0).field("half", "f64", 8);
    auto u = rt.spawn("u", p, counter);
    rt.send(u, "Inc", atto::i64(5));
    rt.upgrade(u, v2, [](atto::Turn &) { throw std::runtime_error("migration bug"); });
    rt.run();
    rt.send(u, "Get");
    rt.send(u, "Inc", atto::i64(2));
    rt.send(u, "Get");
    rt.upgrade(u, v2, [](atto::Turn &t) {   // v2 cannot read Inc
        if (t.is_migration()) t.set_f64(8, static_cast<double>(t.get_i64(0)) / 2);
        else t.reply("Value", atto::f64(t.get_f64(8)));
    });
    threw = false;
    try { rt.send(u, "Inc", atto::i64(1)); } catch (const atto::Error &e) { threw = e.status == ATTO_E_PROTOCOL; }
    CHECK(threw);
    rt.run();
    CHECK(rt.recv(m) && atto::as_i64(m.payload) == 5);
    CHECK(rt.recv(m) && atto::as_f64(m.payload) == 3.5);
    CHECK(rt.control(c) && c.kind == ATTO_CONTROL_ROLLED_BACK);
    CHECK(rt.control(c) && c.kind == ATTO_CONTROL_UPGRADED);
    CHECK(!rt.control(c));

    // An upgrade that waits too long is rolled back, and another one may follow.
    auto w = rt.spawn("w", p, counter);
    rt.send(w, "Inc", atto::i64(5));
    bool given_up_ran = false;
    rt.upgrade(w, v2, [&](atto::Turn &) { given_up_ran = true; });
    rt.upgrade_limit(w, 60000);
    threw = false;
    try { rt.send(w, "Inc", atto::i64(1)); } catch (const atto::Error &e) { threw = e.status == ATTO_E_PROTOCOL; }
    CHECK(threw);   // it still waits
    rt.upgrade_limit(w, 0);
    CHECK(rt.control(c) && c.actor == w && c.kind == ATTO_CONTROL_ROLLED_BACK && c.detail == ATTO_E_TIMEOUT);
    threw = false;
    try { rt.upgrade_limit(w, 0); } catch (const atto::Error &e) { threw = e.status == ATTO_E_STATE; }
    CHECK(threw);
    rt.send(w, "Inc", atto::i64(2));
    rt.send(w, "Get");
    rt.run();
    CHECK(rt.recv(m) && atto::as_i64(m.payload) == 7);
    rt.upgrade(w, v2, [](atto::Turn &) {});
    rt.run();
    CHECK(!given_up_ran && rt.control(c) && c.kind == ATTO_CONTROL_UPGRADED);

    // The old handler also answers a request whose answer changed.
    atto::Protocol q1, q2;
    q1.receives("Get", "unit").sends("Value", "i64").answers("Get", "Value");
    q2.receives("Get", "unit").sends("Value", "f64").answers("Get", "Value").state(2);
    auto q = rt.spawn("q", q1, [](atto::Turn &t) { t.reply("Value", atto::i64(5)); });
    auto asked = rt.ask(q, "Get");
    rt.upgrade(q, q2, [](atto::Turn &t) { if (!t.is_migration()) t.reply("Value", atto::f64(2.5)); });
    threw = false;
    try { rt.ask(q, "Get"); } catch (const atto::Error &e) { threw = e.status == ATTO_E_PROTOCOL; }
    CHECK(threw);
    rt.run();
    CHECK(rt.poll(asked, m) && m.kind == "i64" && atto::as_i64(m.payload) == 5);
    m = rt.call(q, "Get");
    CHECK(m.kind == "f64" && atto::as_f64(m.payload) == 2.5);
    CHECK(rt.control(c) && c.kind == ATTO_CONTROL_UPGRADED);
    rt.send(a, "Get");
    rt.run();
    CHECK(rt.recv(m) && m.kind.empty());

    // Merged from PR #1: echo over request/reply with structured values, plus lifecycle.
    atto::Protocol ep;
    ep.receives("Echo", "value").sends("Echoed", "value");
    auto echo = rt.spawn("echo", ep, [](atto::Turn &t) {
        t.reply("Echoed", atto::Value::map({{"echoed", t.value()}}).encode());
    });
    atto::Value msg = atto::Value::map({{"z", atto::Value::list({1, 2.5, "three", nullptr, true})},
                                        {"a", atto::ActorRef{echo}}});
    auto r = rt.call(echo, "Echo", msg.encode());
    auto got = atto::Value::decode(r.payload);
    CHECK(r.type == "Echoed" && got.get("echoed") && *got.get("echoed") == msg);
    CHECK(got.get("echoed")->get("a")->as_actor() == atto::ActorRef{echo});

    atto::Protocol lp;
    lp.receives("Get", "unit").sends("Value", "i64").sends("Bye", "i64").field("n", "i64", 0).on_start("i64").on_stop();
    auto life = rt.spawn("life", lp, [](atto::Turn &t) {
        if (t.is_start()) t.set_i64(0, atto::as_i64(t.payload()));
        else if (t.is_stop()) t.send(ATTO_HOST, "Bye", atto::i64(t.get_i64(0)));
        else t.reply("Value", atto::i64(t.get_i64(0)));
    }, 4096, 0, atto::i64(7));
    CHECK(atto::as_i64(rt.call(life, "Get").payload) == 7);
    rt.stop(life);
    rt.run();
    CHECK(rt.recv(m) && m.type == "Bye" && atto::as_i64(m.payload) == 7);
    CHECK(rt.state(life) == ATTO_ACTOR_STOPPED);

    std::printf("c++: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
