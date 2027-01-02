# Native actor images

`atto/native_image.h` runs actors that atto-source.llvm or atto-source.cranelift
compiled to machine code. They share one `atto_system` with actors written in
other languages: same mail, budgets, faults and CONTROL notices. It is a layer
on the public API, and `actor.c` does not know about it.

Scope: int state, int mail, Linux and macOS. All nine language bindings can use it.

## Build an image

```sh
orescranelift emit-native-actor-image-v1 counter.atto counter.o
orescranelift emit-native-actor-interface-v1 counter.atto counter.attoabi counter.attoi
# or: oreslang-llvmc --target=host --actor-abi=counter.attoabi counter.atto, then compile the IR
cc -shared -fPIC -Isrc/include counter.o src/native_image_stub.c -o counter.so
```

The stub is required. A compiled actor imports eight runtime functions by name.
Left to the system loader, those names reach whichever runtime in the process
exported them first, or none. The stub keeps them inside the image and forwards
them to the host that loaded it. An image without the stub is refused.

LLVM's own host cannot run a stubbed image, because it does not bind the stub.
Link the same object without the stub for that host.

## Run it

```c
atto_native_image *image;
atto_native_host *host;
atto_actor_id counter;
const atto_native_options options = {
    .size = sizeof options, .message_type = "Add", .reply_type = "Total"};

atto_native_image_load("counter.so", expected_sha256, "Counter", &image);
atto_native_image_describe(image, attoabi_text, attoabi_length);
atto_native_host_create(system, &host);
atto_native_spawn(host, image, "counter", &options, &counter);

for (atto_turn_id turn; atto_next_turn(system, &turn) == ATTO_OK;)
    if (atto_native_run_turn(host, turn) == ATTO_E_NO_SUCH_ACTOR)
        run_my_own_actor(turn);
```

An image holds only hashes of its field names. Pass the `.attoabi` file its
compiler wrote to `atto_native_image_describe` right after loading:

- Actors show their real field names, also after a migration.
- The host knows whether the actor replies. Newer compilers record this in the
  image too, so there the host knows it without the file. Without a
  `reply_type`, a reply is named `Reply`. Naming one for an actor that never
  sends is refused.
- If a later image, or its file, says it no longer replies, asks settle as
  `ATTO_E_NO_REPLY`.
- If a later image is the first that replies, the actor starts to reply, with
  the name `Reply`. Asks already in its mailbox are answered too.
- If a later image does not say whether it replies, asks settle as
  `ATTO_E_NO_REPLY` unless you named a `reply_type` at spawn.

The host compares the whole file with the loaded image and refuses any
difference. Only an image from an older compiler does not record `replies`, so
there the host believes the file. The file has no names for the messages, so
without your own they are `Message` and `Reply`.

The older state manifest (`--actor-state-manifest`) is accepted too. It gives the
field names, but does not say whether the actor replies.

`atto_native_publish(host, counter, next)` gives the live actor new code.

## From other languages

Every binding has the same three functions. In Python:

```python
import atto_actors as atto

rt = atto.Runtime()
image = rt.load_image("counter.so", "Counter", manifest="counter.attoabi")
counter = rt.spawn_native("counter", image, message="Add", reply="Total")
rt.call(counter, "Add", 5)          # ("Total", 5)

rt.publish(counter, rt.load_image("counter-v2.so", "Counter", manifest="counter-v2.attoabi"))
```

Native actors share the runtime with actors written in the host language. They
message each other, and `run` serves both.

| | Load | Spawn | New code |
| --- | --- | --- | --- |
| Python, Ruby | `rt.load_image` | `rt.spawn_native` | `rt.publish` |
| Node, PHP | `rt.loadImage` | `rt.spawnNative` | `rt.publish` |
| Java | `rt.loadImage` | `rt.spawnNative` | `rt.publish` |
| .NET | `rt.LoadImage` | `rt.SpawnNative` | `rt.Publish` |
| Rust | `NativeImage::load`, `.describe` | `rt.spawn_native` | `rt.publish` |
| Go | `atto.LoadImage` | `rt.SpawnNative` | `rt.Publish` |
| Erlang | `atto_actors:load_image` | `atto_actors:spawn_native` | `atto_actors:publish` |

`publish` is only for native actors, and `upgrade` is only for the others. Each
refuses the wrong kind. Erlang loads images and runs native turns on dirty
schedulers, so a slow actor does not block the BEAM's normal ones.

## How image behavior maps

| Image | Here |
| --- | --- |
| field `i` | heap cell at offset `i * 8`; initialized once, during START; `val` fields are read-only |
| panic, or any call the host refuses | the turn fails and the actor stops, even if the image ignores the refusal |
| value from `self.send` | the reply, if the image or its `.attoabi` says the actor sends or the caller gave a `reply_type` |
| new code, same state schema | used from the next turn |
| new code, the first that replies | one MIGRATE turn adds the reply; with the same state schema, all values stay |
| new code, new state schema | one MIGRATE turn: written blocks first, then fields carried by name |
| failed migration | old state and code stay, with a `ROLLED_BACK` notice |
| a migration that waits longer than `atto_actor_upgrade_limit` allows | the same, and `publish` may be called again |

An image returns 0 both for "sent 0" and "sent nothing". If neither the image
nor an `.attoabi` file says which, and there is no `reply_type`, an ask settles
as `ATTO_E_NO_REPLY` instead of a made-up zero.

## Limits

- Native code is trusted. A crash in an image takes the process down, and a
  library's constructors run while it loads. The digest identifies a file. It
  does not vouch for it.
- Images are never unloaded, because closing a native library is not reliable
  on every platform.
- Version 1 of the image format records no length. This host reads exactly
  eight descriptor words and refuses unknown flags, extra heap slots, String
  mail and field types other than int.
- Supervisor restart, canary rollout and operation receipts exist only in LLVM's host.

## Tests

`make test`, `make test-asan` and `make test-tsan` use hand-written images that
also misbehave on purpose. `scripts/test-native-images.sh` needs both compilers.
It builds the same actors with each and runs every pairing of running image and
upgrade. `.github/workflows/native-images.yml` runs it with pinned commits of both
compilers. If a change here needs a newer compiler, move its pin in the same pull
request. Both compiler repositories run the script too, against a pinned commit
of this one. Every night the same workflow tests the newest `main` of all three
together. If only that run fails, suspect a compiler change: its summary lists the
three commits.
