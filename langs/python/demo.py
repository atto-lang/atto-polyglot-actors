"""Echo-actor demo: spawn a Python actor behind the C console host."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import atto_abi as ato  # noqa: E402


def on_message(ctx, actor, msg, out):
    # Echo the message inside a map, the same shape the C conformance test
    # uses: { "echoed": <msg> }. out is a ctypes pointer; out[0] = value.
    out[0] = ato.map_of([("echoed", msg)])


def main() -> int:
    pid = ato.spawn(on_message)
    if pid == 0:
        print("spawn failed", file=sys.stderr)
        return 1
    reply = ato.send(pid, ato.string("hello from python"))
    echoed = ato.map_get(reply, "echoed")
    assert echoed is not None and ato.as_string(echoed) == "hello from python"
    print(f"python actor pid={pid} echoed={ato.as_string(echoed)!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())