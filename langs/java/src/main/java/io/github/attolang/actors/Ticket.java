package io.github.attolang.actors;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;

/** One-shot wake ticket. wake() may be called from any thread. */
public final class Ticket {
    private final MemorySegment s;
    public final long id;
    private final Protocol protocol;

    Ticket(MemorySegment s, long id, Protocol protocol) {
        this.s = s;
        this.id = id;
        this.protocol = protocol;
    }

    public void wake(String type, Object value) {
        byte[] b = Codec.encode(protocol.receives.get(type), value);
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.wake, s, id, a.allocateFrom(type), Native.bytes(a, b), b.length), "wake " + type);
        }
    }

    public void cancel() { Native.check(Native.call(Native.ticketCancel, s, id), "ticket_cancel"); }
}
