// atto/actor.hpp — header-only C++17 layer over atto/actor.h.
//
// RAII for systems/protocols, exceptions on the C++ side only: every handler
// runs inside Runtime::run_once, which catches and reports ATTO_E_GUEST_FAULT,
// so no C++ exception ever unwinds through the C ABI.
#ifndef ATTO_ACTOR_HPP
#define ATTO_ACTOR_HPP

#include "atto/actor.h"

#include <algorithm>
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

// ---- structured values ("value" kind): canonical encoding, see actor.h -------------

struct ActorRef {
    std::uint64_t id;
    bool operator==(const ActorRef &o) const { return id == o.id; }
};

class Value {
public:
    enum class Tag : std::uint8_t { Nil = 0, Bool, I64, F64, Str, Bytes, List, Map, Actor };
    using List = std::vector<Value>;
    using Map = std::vector<std::pair<std::string, Value>>;  // encoded sorted by key bytes

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : tag_(Tag::Bool), b_(b) {}
    Value(int v) : tag_(Tag::I64), i_(v) {}
    Value(std::int64_t v) : tag_(Tag::I64), i_(v) {}
    Value(double v) : tag_(Tag::F64), f_(v) {}
    Value(const char *s) : tag_(Tag::Str), s_(s) {}
    Value(std::string s) : tag_(Tag::Str), s_(std::move(s)) {}
    Value(ActorRef a) : tag_(Tag::Actor), i_(static_cast<std::int64_t>(a.id)) {}
    static Value bytes(Bytes b) { Value v; v.tag_ = Tag::Bytes; v.bytes_ = std::move(b); return v; }
    static Value list(List l) { Value v; v.tag_ = Tag::List; v.list_ = std::move(l); return v; }
    static Value map(Map m) { Value v; v.tag_ = Tag::Map; v.map_ = std::move(m); return v; }

    Tag tag() const { return tag_; }
    bool as_bool() const { return b_; }
    std::int64_t as_i64() const { return i_; }
    double as_f64() const { return f_; }
    const std::string &as_str() const { return s_; }
    const Bytes &as_bytes() const { return bytes_; }
    const List &as_list() const { return list_; }
    const Map &as_map() const { return map_; }
    ActorRef as_actor() const { return ActorRef{static_cast<std::uint64_t>(i_)}; }
    const Value *get(const std::string &key) const {
        for (auto &kv : map_) if (kv.first == key) return &kv.second;
        return nullptr;
    }

    Bytes encode() const { Bytes out; encode_into(out); return out; }
    static Value decode(const Bytes &b) {
        check(atto_value_validate(b.data(), static_cast<std::uint32_t>(b.size())), "atto_value_validate");
        std::size_t pos = 0;
        return decode_at(b, pos);
    }
    bool operator==(const Value &o) const { return encode() == o.encode(); }  // canonical: bytes equal iff values equal

private:
    Tag tag_ = Tag::Nil;
    bool b_ = false;
    std::int64_t i_ = 0;
    double f_ = 0;
    std::string s_;
    Bytes bytes_;
    List list_;
    Map map_;

    static void u32(Bytes &o, std::uint32_t v) { for (int i = 0; i < 4; i++) o.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    static std::uint32_t rd32(const Bytes &b, std::size_t &p) {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; i++) v |= static_cast<std::uint32_t>(b[p + i]) << (8 * i);
        p += 4;
        return v;
    }
    void encode_into(Bytes &o) const {
        o.push_back(static_cast<std::uint8_t>(tag_));
        std::uint8_t e[8];
        switch (tag_) {
        case Tag::Nil: break;
        case Tag::Bool: o.push_back(b_ ? 1 : 0); break;
        case Tag::I64: case Tag::Actor: atto_encode_i64(i_, e); o.insert(o.end(), e, e + 8); break;
        case Tag::F64: atto_encode_f64(f_, e); o.insert(o.end(), e, e + 8); break;
        case Tag::Str: u32(o, static_cast<std::uint32_t>(s_.size())); o.insert(o.end(), s_.begin(), s_.end()); break;
        case Tag::Bytes: u32(o, static_cast<std::uint32_t>(bytes_.size())); o.insert(o.end(), bytes_.begin(), bytes_.end()); break;
        case Tag::List: u32(o, static_cast<std::uint32_t>(list_.size())); for (auto &v : list_) v.encode_into(o); break;
        case Tag::Map: {
            std::vector<const std::pair<std::string, Value> *> sorted;
            for (auto &kv : map_) sorted.push_back(&kv);
            std::sort(sorted.begin(), sorted.end(), [](auto *a, auto *b) { return a->first < b->first; });  // char_traits: bytewise
            u32(o, static_cast<std::uint32_t>(sorted.size()));
            for (auto *kv : sorted) {
                u32(o, static_cast<std::uint32_t>(kv->first.size()));
                o.insert(o.end(), kv->first.begin(), kv->first.end());
                kv->second.encode_into(o);
            }
            break;
        }
        }
    }
    static Value decode_at(const Bytes &b, std::size_t &p) {  // input already validated
        Value v;
        v.tag_ = static_cast<Tag>(b[p++]);
        std::uint32_t n;
        switch (v.tag_) {
        case Tag::Nil: break;
        case Tag::Bool: v.b_ = b[p++] == 1; break;
        case Tag::I64: case Tag::Actor: v.i_ = atto_decode_i64(&b[p]); p += 8; break;
        case Tag::F64: v.f_ = atto_decode_f64(&b[p]); p += 8; break;
        case Tag::Str: n = rd32(b, p); v.s_.assign(reinterpret_cast<const char *>(b.data() + p), n); p += n; break;
        case Tag::Bytes: n = rd32(b, p); v.bytes_.assign(b.begin() + p, b.begin() + p + n); p += n; break;
        case Tag::List: n = rd32(b, p); for (std::uint32_t i = 0; i < n; i++) v.list_.push_back(decode_at(b, p)); break;
        case Tag::Map:
            n = rd32(b, p);
            for (std::uint32_t i = 0; i < n; i++) {
                std::uint32_t kl = rd32(b, p);
                std::string k(reinterpret_cast<const char *>(b.data() + p), kl);
                p += kl;
                v.map_.emplace_back(std::move(k), decode_at(b, p));
            }
            break;
        }
        return v;
    }
};

class Protocol {
public:
    Protocol() { check(atto_protocol_create(&p_), "atto_protocol_create"); }
    ~Protocol() { atto_protocol_destroy(p_); }
    Protocol(const Protocol &) = delete;
    Protocol &operator=(const Protocol &) = delete;
    Protocol &receives(const char *type, const char *kind) { check(atto_protocol_receives(p_, type, kind), type); return *this; }
    Protocol &sends(const char *type, const char *kind) { check(atto_protocol_sends(p_, type, kind), type); return *this; }
    // Declares a possible answer of a request: see atto_protocol_answers.
    Protocol &answers(const char *request, const char *answer) { check(atto_protocol_answers(p_, request, answer), request); return *this; }
    Protocol &state(std::uint32_t version) { check(atto_protocol_state(p_, version), "state"); return *this; }
    Protocol &field(const char *name, const char *kind, std::uint32_t offset) { check(atto_protocol_field(p_, name, kind, offset), name); return *this; }
    Protocol &on_start(const char *init_kind) { check(atto_protocol_on_start(p_, init_kind), "on_start"); return *this; }
    Protocol &on_stop() { check(atto_protocol_on_stop(p_), "on_stop"); return *this; }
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
    bool is_start() const { return kind_ == ATTO_TURN_START; }
    bool is_stop() const { return kind_ == ATTO_TURN_STOP; }
    Value value() const { return Value::decode(payload_); }
    const std::string &type() const { return type_; }
    const Bytes &payload() const { return payload_; }

    void send(ActorId to, const char *type, const Bytes &payload = {}) {
        check(atto_turn_send(s_, t_, to, type, payload.data(), static_cast<std::uint32_t>(payload.size())), "atto_turn_send");
    }
    // Answers an ask (once), or sends back to the sender for ordinary mail.
    void reply(const char *type, const Bytes &payload = {}) {
        check(atto_turn_reply(s_, t_, type, payload.data(), static_cast<std::uint32_t>(payload.size())), "atto_turn_reply");
    }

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

// kind is the payload kind of an ask's reply ("i64", ...), and empty for other mail.
struct Message { ActorId sender; std::string type; Bytes payload; std::string kind{}; };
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
                  std::uint64_t max_heap = 1 << 16, std::uint32_t mailbox = 0, const Bytes &init = {}) {
        ActorId id;
        check(atto_actor_spawn(s_, name, "c++", p.get(), init.data(), static_cast<std::uint32_t>(init.size()),
                               max_heap, mailbox, &id), "atto_actor_spawn");
        handlers_[id] = std::move(handler);
        return id;
    }
    // The old handler finishes mail that only the old protocol can read. Then handler gets
    // the MIGRATE turn and everything after; if that turn fails, the old handler stays.
    void upgrade(ActorId id, const Protocol &next, Handler handler) {
        check(atto_actor_upgrade(s_, id, next.get()), "atto_actor_upgrade");
        pending_[id] = std::move(handler);
    }
    // Rolls a waiting upgrade back if its MIGRATE turn has not started in wait_ms from now, or
    // at once for 0. The old handler keeps all mail. Throws ATTO_E_STATE if no upgrade waits.
    void upgrade_limit(ActorId id, std::int64_t wait_ms) { check(atto_actor_upgrade_limit(s_, id, wait_ms), "atto_actor_upgrade_limit"); }
    void stop(ActorId id) { check(atto_actor_stop(s_, id), "atto_actor_stop"); }
    std::int32_t state(ActorId id) { std::int32_t st; check(atto_actor_state(s_, id, &st), "atto_actor_state"); return st; }
    void send(ActorId to, const char *type, const Bytes &payload = {}) {
        check(atto_send(s_, to, type, payload.data(), static_cast<std::uint32_t>(payload.size())), "atto_send");
    }

    // Request/reply: the reply settles exactly once (see atto_ask). call() drives
    // turns on this thread until it settles and throws Error on a non-OK outcome.
    atto_ask_id ask(ActorId to, const char *type, const Bytes &payload = {}) {
        atto_ask_id k;
        check(atto_ask(s_, to, type, payload.data(), static_cast<std::uint32_t>(payload.size()), &k), "atto_ask");
        return k;
    }
    // true + out filled once settled; false while pending.
    bool poll(atto_ask_id k, Message &out) {
        std::int32_t outcome = 0;
        std::uint32_t tl = 0, pl = 0;
        atto_status st = atto_ask_poll(s_, k, &outcome, nullptr, 0, &tl, nullptr, 0, &pl);
        if (st == ATTO_IDLE) return false;
        if (st == ATTO_E_BUFFER) {
            std::vector<char> tb(tl + 1);
            out.payload.resize(pl);
            if (const char *kind = atto_ask_kind(s_, k)) out.kind = kind;
            st = atto_ask_poll(s_, k, &outcome, tb.data(), tl + 1, &tl, out.payload.data(), pl, &pl);
            out.type.assign(tb.data(), tl);
        }
        check(st, "atto_ask_poll");
        check(outcome, "ask outcome");
        return true;
    }
    Message call(ActorId to, const char *type, const Bytes &payload = {}) {
        atto_ask_id k = ask(to, type, payload);
        Message m{to, {}, {}};
        while (!poll(k, m))
            if (!run_once()) throw Error(ATTO_E_STATE, "call: idle before the ask settled");
        return m;
    }

    // Runs one turn. Returns false when idle. Guest exceptions become a fault outcome.
    bool run_once() {
        atto_turn_id t;
        atto_status st = atto_next_turn(s_, &t);
        if (st == ATTO_IDLE) return false;
        check(st, "atto_next_turn");
        atto_status outcome = ATTO_OK;
        ActorId migrated = 0;
        Handler previous;
        try {
            Turn turn(s_, t);
            auto next = turn.is_migration() ? pending_.find(turn.self()) : pending_.end();
            if (next != pending_.end()) {
                migrated = turn.self();
                previous = std::move(handlers_[migrated]);
                handlers_[migrated] = std::move(next->second);
                pending_.erase(next);
            }
            auto it = handlers_.find(turn.self());
            if (it == handlers_.end()) outcome = ATTO_E_GUEST_FAULT;
            else it->second(turn);
        } catch (...) {
            outcome = ATTO_E_GUEST_FAULT;
        }
        check(atto_turn_end(s_, t, outcome), "atto_turn_end");
        if (migrated && outcome != ATTO_OK) handlers_[migrated] = std::move(previous);
        return true;
    }
    std::size_t run() { std::size_t n = 0; while (run_once()) n++; return n; }

    bool recv(Message &out) {
        out.kind.clear();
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
    std::unordered_map<ActorId, Handler> handlers_, pending_;  // pending: waits for its MIGRATE turn
};

}  // namespace atto

#endif  // ATTO_ACTOR_HPP
