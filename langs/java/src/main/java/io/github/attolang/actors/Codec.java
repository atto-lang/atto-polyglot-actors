package io.github.attolang.actors;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/** Canonical v1 scalar interchange: little-endian, bool exactly 0/1. */
public final class Codec {
    private Codec() {}

    public static byte[] encode(String kind, Object v) {
        if (kind == null) return v == null ? new byte[0] : (byte[]) v; // undeclared: core rejects
        return switch (kind) {
            case "unit" -> new byte[0];
            case "bool" -> new byte[] {(byte) (((Boolean) v) ? 1 : 0)};
            case "i64" -> le(8).putLong(((Number) v).longValue()).array();
            case "f64" -> le(8).putDouble(((Number) v).doubleValue()).array();
            case "utf8" -> ((String) v).getBytes(StandardCharsets.UTF_8);
            case "bytes" -> (byte[]) v;
            case "value" -> Values.encode(v);
            default -> throw new AttoException(Status.INVALID_ARG, "kind " + kind);
        };
    }

    public static Object decode(String kind, byte[] b) {
        return switch (kind) {
            case "unit" -> null;
            case "bool" -> b[0] == 1;
            case "i64" -> i64(b);
            case "f64" -> f64(b);
            case "utf8" -> new String(b, StandardCharsets.UTF_8);
            case "value" -> Values.decode(b);
            default -> b;
        };
    }

    public static long i64(byte[] b) { return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).getLong(); }
    public static double f64(byte[] b) { return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).getDouble(); }

    private static ByteBuffer le(int n) { return ByteBuffer.allocate(n).order(ByteOrder.LITTLE_ENDIAN); }
}
