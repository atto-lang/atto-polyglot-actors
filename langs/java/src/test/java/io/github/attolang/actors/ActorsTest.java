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
            long a = rt.spawn("a", counterProto(), COUNTER);
            rt.send(a, "Inc", 5L);
            rt.send(a, "Get", null);
            rt.send(a, "Inc", 2L);
            rt.send(a, "Get", null);
            Protocol v2 = new Protocol().receives("Get", "unit").sends("Value", "f64")
                .state(2).field("count", "i64", 0).field("half", "f64", 8);
            rt.upgrade(a, v2, t -> { // v2 cannot read Inc
                if (t.isMigration()) t.setF64("half", t.getI64("count") / 2.0);
                else t.reply("Value", t.getF64("half"));
            });
            expect(Status.PROTOCOL, () -> rt.send(a, "Inc", 1L), "only the old protocol reads Inc");
            rt.run();
            check(Codec.i64(rt.recv().payload()) == 5, "mail before the last Inc ran on the old handler");
            check(Codec.f64(rt.recv().payload()) == 3.5, "mail behind it ran on the new handler");
            check(rt.controls().stream().map(Runtime.Control::kind).toList()
                .equals(List.of(Status.CONTROL_UPGRADED)), "no old mail was lost");
        }

        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", counterProto(), COUNTER);
            Protocol v2 = new Protocol().receives("Get", "unit").sends("Value", "f64").state(2);
            List<String> ran = new java.util.ArrayList<>();
            rt.send(a, "Inc", 5L);
            rt.upgrade(a, v2, t -> ran.add("given up"));
            rt.upgradeLimit(a, 60000);
            expect(Status.PROTOCOL, () -> rt.send(a, "Inc", 1L), "the upgrade still waits");
            rt.upgradeLimit(a, 0);
            check(rt.controls().equals(List.of(new Runtime.Control(a, Status.CONTROL_ROLLED_BACK, Status.TIMEOUT))), "given up");
            check(Status.name(Status.TIMEOUT).equals("ATTO_E_TIMEOUT") && Status.name(Status.IDLE).equals("ATTO_IDLE"), "status names");
            expect(Status.STATE, () -> rt.upgradeLimit(a, 0), "no upgrade waits");
            rt.send(a, "Inc", 2L);
            rt.send(a, "Get", null);
            rt.run();
            check(Codec.i64(rt.recv().payload()) == 7, "no mail was lost");
            rt.upgrade(a, v2, t -> ran.add("next"));
            rt.run();
            check(ran.equals(List.of("next")), "only the next upgrade ran");
        }

        try (Runtime rt = new Runtime()) {
            long a = rt.spawn("a", new Protocol().receives("Get", "unit").sends("Value", "i64").answers("Get", "Value"),
                t -> t.reply("Value", 5L));
            Runtime.Ask asked = rt.ask(a, "Get", null);
            rt.upgrade(a, new Protocol().receives("Get", "unit").sends("Value", "f64").answers("Get", "Value").state(2),
                t -> { if (!t.isMigration()) t.reply("Value", 2.5); });
            expect(Status.PROTOCOL, () -> rt.ask(a, "Get", null), "the answer of Get is changing");
            rt.run();
            check(asked.poll().value().equals(5L), "the old handler answered what it was asked");
            check(rt.call(a, "Get", null).value().equals(2.5), "the new handler answers after the switch");
        }

        try (Runtime rt = new Runtime()) {
            String j = rt.abiJson(rt.spawn("counter", counterProto(), COUNTER));
            check(j.contains("\"substrate\":\"jvm\"") && j.contains("\"guest_language\":\"java\""), "actor description");
        }

        // ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----
        try (Runtime rt = new Runtime()) {
            long e = rt.spawn("echo", new Protocol().receives("Echo", "value").receives("Ignore", "unit").sends("Echoed", "value"),
                t -> { if (t.type.equals("Echo")) t.reply("Echoed", Map.of("echoed", t.value())); });
            Map<String, Object> msg = new java.util.LinkedHashMap<>();
            msg.put("a", new Values.ActorRef(e));
            msg.put("nested", Map.of("k", Map.of()));
            msg.put("z", java.util.Arrays.asList(1L, 2.5, "three", null, true));
            Runtime.Reply r = rt.call(e, "Echo", msg);
            check("Echoed".equals(r.type()) && r.value().equals(Map.of("echoed", msg)), "echo round trip " + r);
            check(java.util.Arrays.equals(Values.encode(Map.of("b", 1L, "a", 2L)), Values.encode(new java.util.TreeMap<>(Map.of("a", 2L, "b", 1L)))), "canonical");
            expect(Status.NO_REPLY, () -> rt.call(e, "Ignore", null), "no reply");
            expect(Status.PAYLOAD, () -> rt.sendRaw(e, "Echo", new byte[] {7, 2, 0, 0, 0}), "truncated map");
        }

        try (Runtime rt = new Runtime()) {
            Protocol p = new Protocol().receives("Get", "unit").sends("Value", "i64").sends("Bye", "i64")
                .field("n", "i64", 0).onStart("i64").onStop();
            long a = rt.spawn("life", p, t -> {
                if (t.isStart()) t.setI64("n", (long) t.value());
                else if (t.isStop()) t.send(Status.HOST, "Bye", t.getI64("n"));
                else t.reply("Value", t.getI64("n"));
            }, 4096, 0, 7L);
            check(rt.call(a, "Get", null).equals(new Runtime.Reply("Value", 7L)), "start init");
            rt.stop(a);
            rt.run();
            Runtime.Message m = rt.recv();
            check(m.sender() == a && m.type().equals("Bye") && Codec.i64(m.payload()) == 7, "stop farewell");
            check(rt.state(a) == Status.STOPPED, "stopped");
        }

        System.out.println("java: " + passed + " passed, " + failures + " failed");
        System.exit(failures == 0 ? 0 : 1);
    }
}
