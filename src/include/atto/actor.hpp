// atto/actor.hpp — header-only C++17 layer over atto/actor.h.
//
// RAII for systems/protocols, exceptions on the C++ side only: every handler
// runs inside Runtime::run_once, which catches and reports ATTO_E_GUEST_FAULT,
// so no C++ exception ever unwinds through the C ABI.
#ifndef ATTO_ACTOR_HPP
#define ATTO_ACTOR_HPP

#include "atto/actor.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace atto {

struct Error : std::runtime_error {
    atto_status status;
    explicit Error(atto_status s, const std::string &what)
        : std::runtime_error(what + ": " + atto_status_name(s)), status(s) {}
};

inline void check(atto_status s, const char *what) {
    if (s != ATTO_OK) throw Error(s, what);
}

using ActorId = atto_actor_id;
using Bytes = std::vector<std::uint8_t>;

inline Bytes i64(std::int64_t v) { Bytes b(8); atto_encode_i64(v, b.data()); return b; }
inline Bytes f64(double v) { Bytes b(8); atto_encode_f64(v, b.data()); return b; }
inline Bytes boolean(bool v) { return Bytes{static_cast<std::uint8_t>(v ? 1 : 0)}; }
inline Bytes utf8(const std::string &s) { return Bytes(s.begin(), s.end()); }
inline std::int64_t as_i64(const Bytes &b) { if (b.size() != 8) throw Error(ATTO_E_PAYLOAD, "as_i64"); return atto_decode_i64(b.data()); }
inline double as_f64(const Bytes &b) { if (b.size() != 8) throw Error(ATTO_E_PAYLOAD, "as_f64"); return atto_decode_f64(b.data()); }

class Protocol {
public:
    Protocol() { check(atto_protocol_create(&p_), "atto_protocol_create"); }
    ~Protocol() { atto_protocol_destroy(p_); }
    Protocol(const Protocol &) = delete;
    Protocol &operator=(const Protocol &) = delete;
    Protocol &receives(const char *type, const char *kind) { check(atto_protocol_receives(p_, type, kind), type); return *this; }
    Protocol &sends(const char *type, const char *kind) { check(atto_protocol_sends(p_, type, kind), type); return *this; }
    Protocol &state(std::uint32_t version) { check(atto_protocol_state(p_, version), "state"); return *this; }
    Protocol &field(const char *name, const char *kind, std::uint32_t offset) { check(atto_protocol_field(p_, name, kind, offset), name); return *this; }
    const atto_protocol *get() const { return p_; }
private:
    atto_protocol *p_ = nullptr;
};

// A view of one turn. Valid only inside the handler it was passed to.
class Turn {
public:
    Turn(atto_system *s, atto_turn_id t) : s_(s), t_(t) {
        check(atto_turn_info(s, t, &self_, &sender_, &kind_), "atto_turn_info");
        std::uint32_t tl = 0, pl = 0;
        check(atto_turn_message(s, t, nullptr, 0, &tl, nullptr, 0, &pl), "atto_turn_message");
        std::vector<char> tb(tl + 1);
        payload_.resize(pl);
        check(atto_turn_message(s, t, tb.data(), tl + 1, &tl, payload_.data(), pl, &pl), "atto_turn_message");
        type_.assign(tb.data(), tl);
    }
    ActorId self() const { return self_; }
    ActorId sender() const { return sender_; }
    bool is_migration() const { return kind_ == ATTO_TURN_MIGRATE; }
    const std::string &type() const { return type_; }
    const Bytes &payload() const { return payload_; }

    void send(ActorId to, const char *type, const Bytes &payload = {}) {
        check(atto_turn_send(s_, t_, to, type, payload.data(), static_cast<std::uint32_t>(payload.size())), "atto_turn_send");
    }
    void reply(const char *type, const Bytes &payload = {}) { send(sender_, type, payload); }

    std::int64_t get_i64(std::uint32_t off) const { std::int64_t v; check(atto_heap_get_i64(s_, t_, off, &v), "heap_get_i64"); return v; }
    void set_i64(std::uint32_t off, std::int64_t v) { check(atto_heap_set_i64(s_, t_, off, v), "heap_set_i64"); }
    double get_f64(std::uint32_t off) const { double v; check(atto_heap_get_f64(s_, t_, off, &v), "heap_get_f64"); return v; }
    void set_f64(std::uint32_t off, double v) { check(atto_heap_set_f64(s_, t_, off, v), "heap_set_f64"); }
    bool get_bool(std::uint32_t off) const { std::uint8_t v; check(atto_heap_get_bool(s_, t_, off, &v), "heap_get_bool"); return v != 0; }
    void set_bool(std::uint32_t off, bool v) { check(atto_heap_set_bool(s_, t_, off, v ? 1 : 0), "heap_set_bool"); }
    std::uint32_t alloc(std::uint32_t size) { std::uint32_t o; check(atto_heap_alloc(s_, t_, size, &o), "heap_alloc"); return o; }
    Bytes read(std::uint32_t off, std::uint32_t len) const { Bytes b(len); check(atto_heap_read(s_, t_, off, b.data(), len), "heap_read"); return b; }
    void write(std::uint32_t off, const Bytes &b) { check(atto_heap_write(s_, t_, off, b.data(), static_cast<std::uint32_t>(b.size())), "heap_write"); }
    atto_ticket_id ticket() { atto_ticket_id k; check(atto_turn_ticket(s_, t_, &k), "turn_ticket"); return k; }

private:
    atto_system *s_;
    atto_turn_id t_;
    ActorId self_ = 0, sender_ = 0;
    std::int32_t kind_ = 0;
    std::string type_;
    Bytes payload_;
};

using Handler = std::function<void(Turn &)>;

struct Message { ActorId sender; std::string type; Bytes payload; };
struct Control { ActorId actor; std::int32_t kind; std::int32_t detail; };

class Runtime {
public:
    explicit Runtime(const char *substrate = "native", std::uint64_t tenant_budget = 64ull << 20) {
        check(atto_system_create(ATTO_ABI_MAJOR, substrate, tenant_budget, &s_), "atto_system_create");
    }
    ~Runtime() { atto_system_destroy(s_); }
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    // handler: receives every turn (check t.is_migration() for upgrades).
    ActorId spawn(const char *name, const Protocol &p, Handler handler,
                  std::uint64_t max_heap = 1 << 16, std::uint32_t mailbox = 0) {
        ActorId id;
        check(atto_actor_spawn(s_, name, "c++", p.get(), max_heap, mailbox, &id), "atto_actor_spawn");
        handlers_[id] = std::move(handler);
        return id;
    }
    void upgrade(ActorId id, const Protocol &next, Handler handler) {
        check(atto_actor_upgrade(s_, id, next.get()), "atto_actor_upgrade");
        handlers_[id] = std::move(handler);  // handles the MIGRATE turn and everything after
    }
    void stop(ActorId id) { check(atto_actor_stop(s_, id), "atto_actor_stop"); }
    std::int32_t state(ActorId id) { std::int32_t st; check(atto_actor_state(s_, id, &st), "atto_actor_state"); return st; }
    void send(ActorId to, const char *type, const Bytes &payload = {}) {
        check(atto_send(s_, to, type, payload.data(), static_cast<std::uint32_t>(payload.size())), "atto_send");
    }

    // Runs one turn. Returns false when idle. Guest exceptions become a fault outcome.
    bool run_once() {
        atto_turn_id t;
        atto_status st = atto_next_turn(s_, &t);
        if (st == ATTO_IDLE) return false;
        check(st, "atto_next_turn");
        atto_status outcome = ATTO_OK;
        try {
            Turn turn(s_, t);
            auto it = handlers_.find(turn.self());
            if (it == handlers_.end()) outcome = ATTO_E_GUEST_FAULT;
            else it->second(turn);
        } catch (...) {
            outcome = ATTO_E_GUEST_FAULT;
        }
        check(atto_turn_end(s_, t, outcome), "atto_turn_end");
        return true;
    }
    std::size_t run() { std::size_t n = 0; while (run_once()) n++; return n; }

    bool recv(Message &out) {
        std::uint32_t tl = 0, pl = 0;
        atto_status st = atto_host_recv(s_, &out.sender, nullptr, 0, &tl, nullptr, 0, &pl);
        if (st == ATTO_IDLE) return false;
        if (st != ATTO_E_BUFFER) check(st, "atto_host_recv");
        std::vector<char> tb(tl + 1);
        out.payload.resize(pl);
        check(atto_host_recv(s_, &out.sender, tb.data(), tl + 1, &tl, out.payload.data(), pl, &pl), "atto_host_recv");
        out.type.assign(tb.data(), tl);
        return true;
    }
    bool control(Control &out) {
        atto_status st = atto_next_control(s_, &out.actor, &out.kind, &out.detail);
        if (st == ATTO_IDLE) return false;
        check(st, "atto_next_control");
        return true;
    }
    std::string abi_json(ActorId id) {
        std::uint32_t len = 0;
        atto_status st = atto_actor_abi_json(s_, id, nullptr, 0, &len);
        if (st != ATTO_E_BUFFER) check(st, "atto_actor_abi_json");
        std::vector<char> b(len + 1);
        check(atto_actor_abi_json(s_, id, b.data(), len + 1, &len), "atto_actor_abi_json");
        return std::string(b.data(), len);
    }
    atto_system *raw() { return s_; }

private:
    atto_system *s_ = nullptr;
    std::unordered_map<ActorId, Handler> handlers_;
};

}  // namespace atto

#endif  // ATTO_ACTOR_HPP
