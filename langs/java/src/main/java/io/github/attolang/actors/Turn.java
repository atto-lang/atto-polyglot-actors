package io.github.attolang.actors;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;

import static java.lang.foreign.ValueLayout.*;

/** One turn of one actor. Valid only inside the handler it is passed to. */
public final class Turn {
    private final Runtime rt;
    private final MemorySegment s;
    private final long t;
    public final long self, sender;
    public final int kind;
    public final String type;
    public final byte[] payload;
    final Protocol protocol;

    Turn(Runtime rt, long t) {
        this.rt = rt;
        this.s = rt.sys;
        this.t = t;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ac = a.allocate(JAVA_LONG), sc = a.allocate(JAVA_LONG), kc = a.allocate(JAVA_INT);
            Native.check(Native.call(Native.turnInfo, s, t, ac, sc, kc), "turn_info");
            self = ac.get(JAVA_LONG, 0);
            sender = sc.get(JAVA_LONG, 0);
            kind = kc.get(JAVA_INT, 0);
            MemorySegment tl = a.allocate(JAVA_INT), pl = a.allocate(JAVA_INT);
            Native.check(Native.call(Native.turnMessage, s, t, MemorySegment.NULL, 0, tl, MemorySegment.NULL, 0, pl), "turn_message");
            int tn = tl.get(JAVA_INT, 0), pn = pl.get(JAVA_INT, 0);
            MemorySegment tb = a.allocate(tn + 1), pb = a.allocate(Math.max(pn, 1));
            Native.check(Native.call(Native.turnMessage, s, t, tb, tn + 1, tl, pb, pn, pl), "turn_message");
            type = tb.getString(0);
            payload = pb.asSlice(0, pn).toArray(JAVA_BYTE);
        }
        if (kind == 1) rt.beginMigration(self);
        protocol = rt.protocols.get(self);
    }

    public boolean isMigration() { return kind == 1; }
    public boolean isStart() { return kind == 2; }
    public boolean isStop() { return kind == 3; }

    public Object value() {
        String k = switch (kind) { case 1 -> "i64"; case 2 -> protocol.startKind; case 3 -> "unit"; default -> protocol.receives.get(type); };
        return Codec.decode(k, payload);
    }

    public void send(long to, String type, Object value) {
        byte[] b = Codec.encode(protocol.sends.get(type), value);
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.turnSend, s, t, to, a.allocateFrom(type), Native.bytes(a, b), b.length), "turn_send " + type);
        }
    }

    /** Answers an ask (at most once), or sends back to the sender for ordinary mail. */
    public void reply(String type, Object value) {
        byte[] b = Codec.encode(protocol.sends.get(type), value);
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.turnReply, s, t, a.allocateFrom(type), Native.bytes(a, b), b.length), "turn_reply " + type);
        }
    }

    private int off(String field) {
        Integer o = protocol.offsets.get(field);
        if (o == null) throw new AttoException(Status.INVALID_ARG, "no field " + field);
        return o;
    }

    public long getI64(String f) { return getI64(off(f)); }
    public void setI64(String f, long v) { setI64(off(f), v); }
    public double getF64(String f) { return getF64(off(f)); }
    public void setF64(String f, double v) { setF64(off(f), v); }
    public boolean getBool(String f) { return getBool(off(f)); }
    public void setBool(String f, boolean v) { setBool(off(f), v); }

    public long getI64(int off) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_LONG);
            Native.check(Native.call(Native.heapGetI64, s, t, off, c), "heap_get_i64");
            return c.get(JAVA_LONG, 0);
        }
    }

    public void setI64(int off, long v) { Native.check(Native.call(Native.heapSetI64, s, t, off, v), "heap_set_i64"); }

    public double getF64(int off) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_DOUBLE);
            Native.check(Native.call(Native.heapGetF64, s, t, off, c), "heap_get_f64");
            return c.get(JAVA_DOUBLE, 0);
        }
    }

    public void setF64(int off, double v) { Native.check(Native.call(Native.heapSetF64, s, t, off, v), "heap_set_f64"); }

    public boolean getBool(int off) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_BYTE);
            Native.check(Native.call(Native.heapGetBool, s, t, off, c), "heap_get_bool");
            return c.get(JAVA_BYTE, 0) == 1;
        }
    }

    public void setBool(int off, boolean v) { Native.check(Native.call(Native.heapSetBool, s, t, off, (byte) (v ? 1 : 0)), "heap_set_bool"); }

    public int alloc(int size) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_INT);
            Native.check(Native.call(Native.heapAlloc, s, t, size, c), "heap_alloc");
            return c.get(JAVA_INT, 0);
        }
    }

    public byte[] read(int off, int len) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment b = a.allocate(Math.max(len, 1));
            Native.check(Native.call(Native.heapRead, s, t, off, b, len), "heap_read");
            return b.asSlice(0, len).toArray(JAVA_BYTE);
        }
    }

    public void write(int off, byte[] data) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.heapWrite, s, t, off, Native.bytes(a, data), data.length), "heap_write");
        }
    }

    /** One-shot wake ticket: another thread may resume this actor by mail. */
    public Ticket ticket() {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_LONG);
            Native.check(Native.call(Native.turnTicket, s, t, c), "turn_ticket");
            return new Ticket(s, c.get(JAVA_LONG, 0), protocol);
        }
    }
}
