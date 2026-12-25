package io.github.attolang.actors;

import java.io.ByteArrayOutputStream;
import java.lang.foreign.Arena;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Structured values ("value" kind; canonical encoding in actor.h).
 * Java mapping: null, Boolean, Long/Integer/Short/Byte (i64), Double/Float (f64), String,
 * byte[] (bytes), List (list), Map with String keys (map; decoded in canonical key order),
 * {@link ActorRef} (actor).
 */
public final class Values {
    private Values() {}

    /** An actor id carried inside a value: an address for mail, not authority. */
    public record ActorRef(long id) {}

    public static byte[] encode(Object v) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        write(out, v);
        return out.toByteArray();
    }

    private static void u32(ByteArrayOutputStream o, int n) { o.writeBytes(le(4).putInt(n).array()); }
    private static ByteBuffer le(int n) { return ByteBuffer.allocate(n).order(ByteOrder.LITTLE_ENDIAN); }

    private static void write(ByteArrayOutputStream o, Object v) {
        switch (v) {
            case null -> o.write(0);
            case Boolean b -> { o.write(1); o.write(b ? 1 : 0); }
            case ActorRef a -> { o.write(8); o.writeBytes(le(8).putLong(a.id()).array()); }
            case Long l -> { o.write(2); o.writeBytes(le(8).putLong(l).array()); }
            case Integer i -> write(o, (long) i);
            case Short s -> write(o, (long) s);
            case Byte b -> write(o, (long) b);
            case Double d -> { o.write(3); o.writeBytes(le(8).putDouble(d).array()); }
            case Float f -> write(o, (double) f);
            case String s -> { byte[] b = s.getBytes(StandardCharsets.UTF_8); o.write(4); u32(o, b.length); o.writeBytes(b); }
            case byte[] b -> { o.write(5); u32(o, b.length); o.writeBytes(b); }
            case List<?> l -> { o.write(6); u32(o, l.size()); for (Object x : l) write(o, x); }
            case Map<?, ?> m -> {
                List<Map.Entry<byte[], Object>> es = new ArrayList<>();
                for (var e : m.entrySet())
                    es.add(Map.entry(((String) e.getKey()).getBytes(StandardCharsets.UTF_8), e.getValue() == null ? NIL : e.getValue()));
                es.sort((a, b) -> Arrays.compareUnsigned(a.getKey(), b.getKey()));
                o.write(7);
                u32(o, es.size());
                for (var e : es) { u32(o, e.getKey().length); o.writeBytes(e.getKey()); write(o, e.getValue() == NIL ? null : e.getValue()); }
            }
            default -> throw new IllegalArgumentException("cannot encode " + v.getClass() + " as an atto value");
        }
    }

    private static final Object NIL = new Object(); // Map.entry rejects null values

    /** Validates with the core, then decodes. */
    public static Object decode(byte[] b) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.valueValidate, Native.bytes(a, b), b.length), "value");
        }
        ByteBuffer buf = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
        return read(buf);
    }

    private static Object read(ByteBuffer b) {
        int tag = b.get() & 0xff;
        switch (tag) {
            case 0: return null;
            case 1: return b.get() == 1;
            case 2: return b.getLong();
            case 3: return b.getDouble();
            case 8: return new ActorRef(b.getLong());
            default: break;
        }
        int n = b.getInt();
        switch (tag) {
            case 4, 5: {
                byte[] raw = new byte[n];
                b.get(raw);
                return tag == 4 ? new String(raw, StandardCharsets.UTF_8) : raw;
            }
            case 6: {
                List<Object> out = new ArrayList<>(n);
                for (int i = 0; i < n; i++) out.add(read(b));
                return out;
            }
            default: {
                Map<String, Object> out = new LinkedHashMap<>();
                for (int i = 0; i < n; i++) {
                    byte[] k = new byte[b.getInt()];
                    b.get(k);
                    out.put(new String(k, StandardCharsets.UTF_8), read(b));
                }
                return out;
            }
        }
    }
}
