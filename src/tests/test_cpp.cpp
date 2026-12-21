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

    std::printf("c++: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
