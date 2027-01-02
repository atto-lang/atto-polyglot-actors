package io.github.attolang.actors;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.LinkedHashMap;
import java.util.Map;

import static java.lang.foreign.ValueLayout.ADDRESS;

/** Language-neutral protocol + state schema. Copied by the runtime at spawn. */
public final class Protocol implements AutoCloseable {
    final MemorySegment ptr;
    final Map<String, String> receives = new LinkedHashMap<>(), sends = new LinkedHashMap<>();
    final Map<String, Integer> offsets = new LinkedHashMap<>();
    String startKind;
    private boolean closed;

    public Protocol() {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment out = a.allocate(ADDRESS);
            Native.check(Native.call(Native.protocolCreate, out), "protocol_create");
            ptr = out.get(ADDRESS, 0);
        }
    }

    /** Only what send, ask and call need to know about a compiled actor's messages. */
    Protocol(String message, String reply) {
        ptr = MemorySegment.NULL;
        closed = true;
        receives.put(message, "i64");
        sends.put(reply != null ? reply : "Reply", "i64");
    }

    public Protocol receives(String type, String kind) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.protocolReceives, ptr, a.allocateFrom(type), a.allocateFrom(kind)), "receives " + type);
        }
        receives.put(type, kind);
        return this;
    }

    public Protocol sends(String type, String kind) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.protocolSends, ptr, a.allocateFrom(type), a.allocateFrom(kind)), "sends " + type);
        }
        sends.put(type, kind);
        return this;
    }

    /**
     * Declares the possible answers of a request. A reply of another type is refused, and an upgrade
     * that changes the answers lets the old handler finish the requests it was sent.
     */
    public Protocol answers(String request, String... types) {
        try (Arena a = Arena.ofConfined()) {
            for (String t : types)
                Native.check(Native.call(Native.protocolAnswers, ptr, a.allocateFrom(request), a.allocateFrom(t)), "answers " + request + " -> " + t);
        }
        return this;
    }

    public Protocol state(int version) {
        Native.check(Native.call(Native.protocolState, ptr, version), "state");
        return this;
    }

    public Protocol field(String name, String kind, int offset) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.protocolField, ptr, a.allocateFrom(name), a.allocateFrom(kind), offset), "field " + name);
        }
        offsets.put(name, offset);
        return this;
    }

    /** First turn is a START turn carrying the spawn init (checked against kind). */
    public Protocol onStart(String kind) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.protocolOnStart, ptr, a.allocateFrom(kind)), "on_start");
        }
        startKind = kind;
        return this;
    }

    /** stop() runs a final STOP turn whose sends are committed. */
    public Protocol onStop() {
        Native.check(Native.call(Native.protocolOnStop, ptr), "on_stop");
        return this;
    }

    @Override
    public void close() {
        if (!closed) {
            closed = true;
            try {
                Native.protocolDestroy.invokeExact(ptr);
            } catch (Throwable t) {
                throw new IllegalStateException(t);
            }
        }
    }
}
