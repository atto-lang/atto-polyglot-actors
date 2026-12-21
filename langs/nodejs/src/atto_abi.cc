// atto_abi.cc — Node/N-API binding for the atto actor ABI.
//
// The actor vtable lives in C++ as a heap allocation; each call converts
// napi values <-> atto_value_t (16-byte POD) and back. N-API strings are
// treated as borrowed views for the duration of the call, which is exactly
// the ABI's ownership contract for collections and spans.
#include <napi.h>

#include <cstdint>
#include <string>
#include <vector>

#include "atto/abi.h"

namespace {

// ---------------------------------------------------------------- value I/O

atto_value_t ToAtto(const Napi::Env& env, const Napi::Value& v) {
  if (v.IsNumber()) {
    double d = v.As<Napi::Number>().DoubleValue();
    if (d >= -9223372036854775808.0 && d <= 9223372036854775807.0 &&
        d == static_cast<double>(static_cast<int64_t>(d))) {
      return atto_i64(static_cast<int64_t>(d));
    }
    return atto_f64(d);
  }
  if (v.IsBoolean()) return atto_bool(v.As<Napi::Boolean>().Value());
  if (v.IsBigInt())
    return atto_i64(static_cast<int64_t>(v.As<Napi::BigInt>().Int64Value()));
  if (v.IsString()) {
    Napi::String s = v.As<Napi::String>();
    size_t len = 0;
    const char* data = s.Utf8Value(&len);
    return atto_string(data, static_cast<uint32_t>(len));
  }
  if (v.IsArray()) {
    Napi::Array arr = v.As<Napi::Array>();
    std::vector<atto_value_t> items(arr.Length());
    for (uint32_t i = 0; i < arr.Length(); i++) items[i] = ToAtto(env, arr[i]);
    return atto_list(items.data(), static_cast<uint32_t>(items.size()));
  }
  if (v.IsObject()) {
    Napi::Object obj = v.As<Napi::Object>();
    Napi::Array keys = obj.GetPropertyNames();
    std::vector<atto_pair_t> pairs(keys.Length());
    for (uint32_t i = 0; i < keys.Length(); i++) {
      Napi::String k = keys[i].As<Napi::String>();
      size_t klen = 0;
      const char* kdata = k.Utf8Value(&klen);
      pairs[i].key = kdata;
      pairs[i].key_len = static_cast<uint32_t>(klen);
      pairs[i].value = ToAtto(env, obj.Get(k));
    }
    return atto_map(pairs.data(), static_cast<uint32_t>(pairs.size()));
  }
  return atto_nil();
}

Napi::Value FromAtto(const Napi::Env& env, atto_value_t v) {
  switch (v.tag) {
    case ATTO_NIL: return env.Null();
    case ATTO_BOOL: return Napi::Boolean::New(env, v.u.b);
    case ATTO_I64: return Napi::BigInt::New(env, v.u.i);
    case ATTO_F64: return Napi::Number::New(env, v.u.f);
    case ATTO_PID: return Napi::Number::New(env, static_cast<double>(v.u.pid));
    case ATTO_STRING: {
      uint32_t len = 0;
      const char* s = atto_as_string(&v, &len);
      if (!s) return env.Null();
      return Napi::String::New(env, s, len);
    }
    case ATTO_LIST: {
      atto_list_t view;
      if (!atto_as_list(&v, &view)) return env.Null();
      Napi::Array out = Napi::Array::New(env, view.len);
      for (uint32_t i = 0; i < view.len; i++)
        out[i] = FromAtto(env, view.items[i]);
      return out;
    }
    case ATTO_MAP: {
      atto_map_t view;
      if (!atto_as_map(&v, &view)) return env.Null();
      Napi::Object out = Napi::Object::New(env);
      for (uint32_t i = 0; i < view.len; i++) {
        const atto_pair_t* p = &view.pairs[i];
        out.Set(Napi::String::New(env, p->key, p->key_len),
                FromAtto(env, p->value));
      }
      return out;
    }
  }
  return env.Null();
}

// ---------------------------------------------------------------- actor ops

struct ActorState {
  Napi::FunctionReference on_message;
  Napi::FunctionReference on_spawn;     // optional
  Napi::FunctionReference on_terminate; // optional
};

int js_on_spawn(void* ctx, uint64_t actor, atto_value_t init) {
  auto* st = static_cast<ActorState*>(ctx);
  if (!st->on_spawn) return 0;
  Napi::Env env = st->on_spawn.Env();
  Napi::Function cb = st->on_spawn.Get(env);
  Napi::Value args[2] = {
      Napi::Number::New(env, static_cast<double>(actor)), FromAtto(env, init)};
  Napi::Value r = cb.Call(args, 2);
  if (r.IsBoolean() && !r.As<Napi::Boolean>().Value()) return 1;
  return 0;
}

void js_on_message(void* ctx, uint64_t actor, atto_value_t msg,
                   atto_value_t* out) {
  auto* st = static_cast<ActorState*>(ctx);
  Napi::Env env = st->on_message.Env();
  Napi::Function cb = st->on_message.Get(env);
  Napi::Value args[2] = {
      Napi::Number::New(env, static_cast<double>(actor)), FromAtto(env, msg)};
  *out = ToAtto(env, cb.Call(args, 2));
}

void js_on_terminate(void* ctx, uint64_t actor) {
  auto* st = static_cast<ActorState*>(ctx);
  if (!st->on_terminate) return;
  Napi::Env env = st->on_terminate.Env();
  Napi::Function cb = st->on_terminate.Get(env);
  cb.Call({Napi::Number::New(env, static_cast<double>(actor))}, 1);
}

// ---------------------------------------------------------------- exports

Napi::Value Spawn(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  if (info.Length() < 1 || !info[0].IsFunction()) {
    Napi::TypeError::New(env, "spawn(onMessage[, {onSpawn, onTerminate}])")
        .ThrowAsJavaScriptException();
    return env.Null();
  }
  auto* st = new ActorState{};
  st->on_message.Reset(info[0].As<Napi::Function>());
  if (info.Length() > 1 && info[1].IsObject()) {
    Napi::Object opts = info[1].As<Napi::Object>();
    if (opts.Has("onSpawn") && opts.Get("onSpawn").IsFunction())
      st->on_spawn.Reset(opts.Get("onSpawn").As<Napi::Function>());
    if (opts.Has("onTerminate") && opts.Get("onTerminate").IsFunction())
      st->on_terminate.Reset(opts.Get("onTerminate").As<Napi::Function>());
  }
  atto_actor_ops_t ops{};
  ops.on_spawn = js_on_spawn;
  ops.on_message = js_on_message;
  ops.on_terminate = js_on_terminate;
  ops.ctx = st;
  uint64_t pid = atto_actor_spawn(atto_console_host(), &ops, atto_nil());
  Napi::Object result = Napi::Object::New(env);
  result.Set("pid", Napi::Number::New(env, static_cast<double>(pid)));
  result.Set("ok", Napi::Boolean::New(env, pid != 0));
  result.Set("state", Napi::External<ActorState>::New(env, st,
      [](Napi::Env, ActorState* s) {
        s->on_message.Reset();
        s->on_spawn.Reset();
        s->on_terminate.Reset();
        delete s;
      }));
  return result;
}

Napi::Value Send(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  if (info.Length() < 2) {
    Napi::TypeError::New(env, "send(pid, message)")
        .ThrowAsJavaScriptException();
    return env.Null();
  }
  uint64_t pid =
      static_cast<uint64_t>(info[0].As<Napi::Number>().DoubleValue());
  return FromAtto(env,
                  atto_console_host()->send(nullptr, pid, ToAtto(env, info[1])));
}

void Init(Napi::Env env, Napi::Object exports) {
  exports.Set("spawn", Napi::Function::New(env, Spawn));
  exports.Set("send", Napi::Function::New(env, Send));
}

NODE_API_MODULE(atto_abi, Init)

}  // namespace
