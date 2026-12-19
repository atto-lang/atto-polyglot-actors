package io.github.attolang.actors;

import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicReference;

/** Conformance scenario for the Java binding (mirrors src/tests/test_core.c). Dependency-free. */
public final class ActorsTest {
    static int failures = 0, passed = 0;

    static void check(boolean cond, String what) {
        if (cond) passed++;
        else { failures++; System.err.println("FAIL " + what); }
    }

    interface Body { void run() throws Exception; }

    static void expect(int status, Body b, String what) {
        try { b.run(); check(false, what + " (no exception)"); }
        catch (AttoException e) { check(e.status == status, what + " got " + Status.name(e.status)); }
        catch (Exception e) { check(false, what + " threw " + e); }
    }

    static Protocol counterProto() {
        return new Protocol().receives("Inc", "i64").receives("Get", "unit").receives("Boom", "unit")
            .sends("Value", "i64").state(1).field("count", "i64", 0);
    }

    static final Runtime.Handler COUNTER = t -> {
        switch (t.type) {
            case "Inc" -> t.setI64("count", t.getI64("count") + (long) t.value());
            case "Get" -> t.reply("Value", t.getI64("count"));
            case "Boom" -> { t.reply("Value", -1L); throw new IllegalStateException("guest bug"); }
            default -> {}
        }
    };

    public static void main(String[] args) throws Exception {
        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", counterProto(), COUNTER), b = rt.spawn("b", counterProto(), COUNTER);
            rt.send(a, "Inc", 40L); rt.send(a, "Inc", 2L); rt.send(b, "Inc", 1000L);
            rt.send(a, "Get", null); rt.send(b, "Get", null);
            check(rt.run() == 5, "five turns");
            Map<Long, Long> got = new HashMap<>();
            for (Runtime.Message m; (m = rt.recv()) != null;) got.put(m.sender(), Codec.i64(m.payload()));
            check(got.equals(Map.of(a, 42L, b, 1000L)), "round trip + isolation " + got);
        }

        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", counterProto(), COUNTER);
            expect(Status.PROTOCOL, () -> rt.sendRaw(a, "Nope", new byte[0]), "undeclared type");
            expect(Status.PAYLOAD, () -> rt.sendRaw(a, "Inc", new byte[] {1, 2}), "short i64");
            long f = rt.spawn("f", new Protocol().receives("Flag", "bool"), t -> {});
            expect(Status.PAYLOAD, () -> rt.sendRaw(f, "Flag", new byte[] {2}), "bool must be 0/1");
        }

        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", counterProto(), COUNTER);
            long before = rt.stats().reserved();
            rt.send(a, "Boom", null);
            rt.run();
            check(rt.state(a) == Status.FAILED, "failed state");
            check(rt.recv() == null, "staged send discarded");
            check(rt.stats().reserved() == before - (64 << 10), "budget refunded");
            check(rt.controls().equals(List.of(new Runtime.Control(a, Status.CONTROL_FAILED, Status.GUEST_FAULT))), "control notice");
        }

        try (Runtime rt = new Runtime("jvm", 100_000)) {
            rt.spawn("a", counterProto(), COUNTER, 80_000, 0);
            expect(Status.ADMISSION, () -> rt.spawn("b", counterProto(), COUNTER, 80_000, 0), "admission");
        }

        try (Runtime rt = new Runtime()) {
            AtomicReference<Ticket> ticket = new AtomicReference<>();
            long a = rt.spawn("w", new Protocol().receives("Start", "unit").receives("Done", "i64").sends("Value", "i64"), t -> {
                if (t.type.equals("Start")) ticket.set(t.ticket());
                else t.send(Status.HOST, "Value", (long) t.value() * 2);
            });
            rt.send(a, "Start", null);
            rt.run();
            Thread th = Thread.ofVirtual().start(() -> ticket.get().wake("Done", 21L));
            th.join();
            expect(Status.TICKET, () -> ticket.get().wake("Done", 1L), "ticket is one-shot");
            rt.run();
            check(Codec.i64(rt.recv().payload()) == 42, "woken by virtual thread");
        }

        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", counterProto(), COUNTER);
            rt.send(a, "Inc", 5L);
            rt.run();
            java.util.function.Supplier<Protocol> v2 = () -> new Protocol().receives("Get", "unit").sends("Value", "f64")
                .state(2).field("count", "i64", 0).field("avg", "f64", 8);
            rt.upgrade(a, v2.get(), t -> { t.setI64("count", 999); throw new IllegalStateException("migration bug"); });
            rt.run();
            rt.send(a, "Get", null);
            rt.run();
            check(Codec.i64(rt.recv().payload()) == 5, "rollback restored heap + handler");
            rt.upgrade(a, v2.get(), t -> {
                if (t.isMigration()) t.setF64("avg", t.getI64("count") / 2.0);
                else t.reply("Value", t.getF64("avg"));
            });
            rt.run();
            rt.send(a, "Get", null);
            rt.run();
            check(Codec.f64(rt.recv().payload()) == 2.5, "migrated state");
            check(rt.controls().stream().map(Runtime.Control::kind).toList()
                .equals(List.of(Status.CONTROL_ROLLED_BACK, Status.CONTROL_UPGRADED)), "upgrade controls");
        }

        try (Runtime rt = new Runtime()) {
            String j = rt.abiJson(rt.spawn("counter", counterProto(), COUNTER));
            check(j.contains("\"substrate\":\"jvm\"") && j.contains("\"guest_language\":\"java\""), "attoabi");
        }

        System.out.println("java: " + passed + " passed, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
