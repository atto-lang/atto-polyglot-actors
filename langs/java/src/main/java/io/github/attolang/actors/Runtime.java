package io.github.attolang.actors;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.io.IOException;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

import static java.lang.foreign.ValueLayout.*;

/**
 * An atto system (one tenant) driven from Java. Turns are pulled with run()/runOnce();
 * several threads may pump concurrently (the core never gives one actor two turns).
 * A handler that throws ends its turn with ATTO_E_GUEST_FAULT; nothing unwinds into C.
 */
public final class Runtime implements AutoCloseable {
    public static final int ABI_MAJOR = 1;

    @FunctionalInterface
    public interface Handler { void handle(Turn t) throws Exception; }

    public record Message(long sender, String type, byte[] payload) {}
    public record Reply(String type, Object value) {}

    /** A one-shot reply ticket, settled exactly once by the core. */
    public final class Ask {
        public final long id;

        Ask(long id) { this.id = id; }

        /** null while pending; the reply once settled; throws AttoException on any other outcome. */
        public Reply poll() {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment oc = a.allocate(JAVA_INT), tl = a.allocate(JAVA_INT), pl = a.allocate(JAVA_INT);
                int st = Native.call(Native.askPoll, sys, id, oc, MemorySegment.NULL, 0, tl, MemorySegment.NULL, 0, pl);
                if (st == Status.IDLE) return null;
                if (st == Status.BUFFER) {
                    int tn = tl.get(JAVA_INT, 0), pn = pl.get(JAVA_INT, 0);
                    MemorySegment tb = a.allocate(tn + 1), pb = a.allocate(Math.max(pn, 1));
                    String kind = Native.askKind(sys, id); // the actor may have been upgraded since
                    Native.check(Native.call(Native.askPoll, sys, id, oc, tb, tn + 1, tl, pb, pn, pl), "ask_poll");
                    String type = tb.getString(0);
                    return new Reply(type, Codec.decode(kind, pb.asSlice(0, pn).toArray(JAVA_BYTE)));
                }
                Native.check(st, "ask_poll");
                Native.check(oc.get(JAVA_INT, 0), "ask");
                return new Reply(null, null);
            }
        }

        public void cancel() { Native.check(Native.call(Native.askCancel, sys, id), "ask_cancel"); }
    }

    public Ask ask(long to, String type, Object value) {
        Protocol p = protocols.get(to);
        byte[] b = Codec.encode(p == null ? null : p.receives.get(type), value);
        try (Arena a = Arena.ofConfined()) {
            MemorySegment k = a.allocate(JAVA_LONG);
            Native.check(Native.call(Native.ask, sys, to, a.allocateFrom(type), Native.bytes(a, b), b.length, k), "ask " + type);
            return new Ask(k.get(JAVA_LONG, 0));
        }
    }

    /** ask() then run turns on this thread until it settles. */
    public Reply call(long to, String type, Object value) {
        Ask k = ask(to, type, value);
        for (;;) {
            Reply r = k.poll();
            if (r != null) return r;
            if (!runOnce()) throw new AttoException(Status.STATE, "call: idle before the ask settled");
        }
    }
    public record Control(long actor, int kind, int detail) {}
    public record Stats(long reserved, long committed, int live) {}

    final MemorySegment sys;
    final Map<Long, Protocol> protocols = new ConcurrentHashMap<>();
    private final Map<Long, Handler> handlers = new ConcurrentHashMap<>();
    private final Map<Long, Object[]> previous = new ConcurrentHashMap<>();
    private final Map<Long, Object[]> pending = new HashMap<>(); // waits for its MIGRATE turn; guarded by itself
    private final Set<Long> natives = ConcurrentHashMap.newKeySet(); // compiled actors
    private volatile MemorySegment nativeHost;                       // created with the first one
    private boolean closed;

    public Runtime() { this("jvm", 64L << 20); }

    public Runtime(String substrate, long tenantBudget) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment out = a.allocate(ADDRESS);
            Native.check(Native.call(Native.systemCreate, ABI_MAJOR, a.allocateFrom(substrate), tenantBudget, out), "system_create");
            sys = out.get(ADDRESS, 0);
        }
    }

    public static int abiVersion() {
        try {
            return (int) Native.abiVersion.invokeExact();
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    public long spawn(String name, Protocol p, Handler h) { return spawn(name, p, h, 64 << 10, 0); }

    public long spawn(String name, Protocol p, Handler h, long maxHeap, int mailbox) { return spawn(name, p, h, maxHeap, mailbox, null); }

    /** init is the START payload when the protocol declares onStart. */
    public long spawn(String name, Protocol p, Handler h, long maxHeap, int mailbox, Object init) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment out = a.allocate(JAVA_LONG);
            byte[] ib = p.startKind == null ? new byte[0] : Codec.encode(p.startKind, init);
            Native.check(Native.call(Native.actorSpawn, sys, a.allocateFrom(name), a.allocateFrom("java"), p.ptr,
                Native.bytes(a, ib), ib.length, maxHeap, mailbox, out), "spawn " + name);
            long id = out.get(JAVA_LONG, 0);
            protocols.put(id, p);
            handlers.put(id, h);
            return id;
        }
    }

    /**
     * Hot upgrade. The old handler first finishes mail that only the old protocol can read. Then h
     * receives the MIGRATE turn and all later mail. Until then, a send that only one of the two
     * protocols can read fails. If the MIGRATE turn fails, the old heap and handler stay.
     */
    public void upgrade(long actor, Protocol next, Handler h) {
        if (natives.contains(actor)) throw new AttoException(Status.STATE, "upgrade: use publish for a native actor");
        synchronized (pending) { // another thread may take the MIGRATE turn at once
            Native.check(Native.call(Native.actorUpgrade, sys, actor, next.ptr), "upgrade");
            pending.put(actor, new Object[] {h, next});
        }
    }

    /**
     * Roll a waiting upgrade back if its MIGRATE turn has not started in waitMs from now, or at once
     * for 0. The old handler keeps all mail, and controls() reports CONTROL_ROLLED_BACK with TIMEOUT.
     * Throws STATE if no upgrade waits.
     */
    public void upgradeLimit(long actor, long waitMs) {
        Native.check(Native.call(Native.actorUpgradeLimit, sys, actor, waitMs), "upgradeLimit");
    }

    void beginMigration(long actor) {
        Object[] next;
        synchronized (pending) { next = pending.remove(actor); }
        if (next == null) return;
        previous.put(actor, new Object[] {handlers.get(actor), protocols.get(actor)});
        handlers.put(actor, (Handler) next[0]);
        protocols.put(actor, (Protocol) next[1]);
    }

    public void send(long to, String type, Object value) {
        Protocol p = protocols.get(to);
        sendRaw(to, type, Codec.encode(p == null ? null : p.receives.get(type), value));
    }

    public void sendRaw(long to, String type, byte[] bytes) {
        try (Arena a = Arena.ofConfined()) {
            Native.check(Native.call(Native.send, sys, to, a.allocateFrom(type), Native.bytes(a, bytes), bytes.length), "send " + type);
        }
    }

    public void stop(long actor) { Native.check(Native.call(Native.actorStop, sys, actor), "stop"); }

    public int state(long actor) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_INT);
            Native.check(Native.call(Native.actorState, sys, actor, c), "state");
            return c.get(JAVA_INT, 0);
        }
    }

    public NativeImage loadImage(Path file, String actorType) throws IOException { return loadImage(file, actorType, null, null); }

    /** See {@link NativeImage#NativeImage}. sha256 and manifest may be null. */
    public NativeImage loadImage(Path file, String actorType, byte[] sha256, Path manifest) throws IOException {
        return new NativeImage(file, actorType, sha256, manifest);
    }

    public long spawnNative(String name, NativeImage image, String message, String reply) {
        return spawnNative(name, image, message, reply, 64 << 10, 0);
    }

    /**
     * Run a compiled actor. It takes long messages of type {@code message} and answers with
     * longs of type {@code reply}. An image loaded with its .attoabi file knows whether it
     * replies, and null then means "Reply". Without that file, pass null if it never sends: a
     * call then fails with NO_REPLY instead of returning a made-up 0.
     */
    public long spawnNative(String name, NativeImage image, String message, String reply, long maxHeap, int mailbox) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment o = a.allocate(NativeImage.Calls.OPTIONS), out = a.allocate(JAVA_LONG);
            o.set(JAVA_INT, 0, (int) NativeImage.Calls.OPTIONS.byteSize());
            o.set(JAVA_INT, 4, mailbox);
            o.set(JAVA_LONG, 8, maxHeap);
            o.set(ADDRESS, 16, a.allocateFrom(message));
            if (reply != null) o.set(ADDRESS, 24, a.allocateFrom(reply));
            Native.check(Native.call(NativeImage.Calls.spawn, nativeHost(), image.pointer(), a.allocateFrom(name), o, out),
                "spawnNative " + name);
            long id = out.get(JAVA_LONG, 0);
            protocols.put(id, new Protocol(message, reply));
            natives.add(id);
            return id;
        }
    }

    private synchronized MemorySegment nativeHost() {
        if (nativeHost == null) {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment out = a.allocate(ADDRESS);
                Native.check(Native.call(NativeImage.Calls.hostCreate, sys, out), "native_host_create");
                nativeHost = out.get(ADDRESS, 0);
            }
        }
        return nativeHost;
    }

    /**
     * Give a live compiled actor new code between two of its turns. State, mailbox and id
     * stay. Fails with STATE if no rule can convert its state, or while an earlier migration
     * still waits. A failed migration keeps the old state and code.
     */
    public void publish(long actor, NativeImage image) {
        if (!natives.contains(actor)) throw new AttoException(Status.NO_SUCH_ACTOR, "publish: not a native actor");
        Native.check(Native.call(NativeImage.Calls.publish, nativeHost, actor, image.pointer()), "publish");
    }

    public boolean runOnce() {
        long t;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment c = a.allocate(JAVA_LONG);
            int st = Native.call(Native.nextTurn, sys, c);
            if (st == Status.IDLE) return false;
            Native.check(st, "next_turn");
            t = c.get(JAVA_LONG, 0);
        }
        MemorySegment host = nativeHost;
        if (host != null) {
            int st = Native.call(NativeImage.Calls.runTurn, host, t);
            if (st != Status.NO_SUCH_ACTOR) { // that one means the actor is ours
                Native.check(st, "native_run_turn");
                return true;
            }
        }
        int outcome = Status.OK;
        long actor = 0;
        boolean migrating = false;
        try {
            Turn turn = new Turn(this, t);
            actor = turn.self;
            migrating = turn.isMigration();
            handlers.get(actor).handle(turn);
        } catch (Throwable e) { // guest fault: never unwinds into C
            outcome = Status.GUEST_FAULT;
        }
        Native.check(Native.call(Native.turnEnd, sys, t, outcome), "turn_end");
        if (migrating) {
            Object[] prev = previous.remove(actor);
            if (outcome != Status.OK && prev != null) {
                handlers.put(actor, (Handler) prev[0]);
                protocols.put(actor, (Protocol) prev[1]);
            }
        }
        return true;
    }

    public int run() {
        int n = 0;
        while (runOnce()) n++;
        return n;
    }

    public Message recv() {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment snd = a.allocate(JAVA_LONG), tl = a.allocate(JAVA_INT), pl = a.allocate(JAVA_INT);
            int st = Native.call(Native.hostRecv, sys, snd, MemorySegment.NULL, 0, tl, MemorySegment.NULL, 0, pl);
            if (st == Status.IDLE) return null;
            if (st != Status.BUFFER) Native.check(st, "host_recv");
            int tn = tl.get(JAVA_INT, 0), pn = pl.get(JAVA_INT, 0);
            MemorySegment tb = a.allocate(tn + 1), pb = a.allocate(Math.max(pn, 1));
            Native.check(Native.call(Native.hostRecv, sys, snd, tb, tn + 1, tl, pb, pn, pl), "host_recv");
            return new Message(snd.get(JAVA_LONG, 0), tb.getString(0), pb.asSlice(0, pn).toArray(JAVA_BYTE));
        }
    }

    public List<Control> controls() {
        List<Control> out = new ArrayList<>();
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ac = a.allocate(JAVA_LONG), kc = a.allocate(JAVA_INT), dc = a.allocate(JAVA_INT);
            while (Native.call(Native.nextControl, sys, ac, kc, dc) == Status.OK)
                out.add(new Control(ac.get(JAVA_LONG, 0), kc.get(JAVA_INT, 0), dc.get(JAVA_INT, 0)));
        }
        return out;
    }

    public Stats stats() {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment r = a.allocate(JAVA_LONG), c = a.allocate(JAVA_LONG), n = a.allocate(JAVA_INT);
            Native.check(Native.call(Native.systemStats, sys, r, c, n), "stats");
            return new Stats(r.get(JAVA_LONG, 0), c.get(JAVA_LONG, 0), n.get(JAVA_INT, 0));
        }
    }

    public String abiJson(long actor) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment n = a.allocate(JAVA_INT);
            int st = Native.call(Native.actorAbiJson, sys, actor, MemorySegment.NULL, 0, n);
            if (st != Status.BUFFER) Native.check(st, "abi_json");
            int len = n.get(JAVA_INT, 0);
            MemorySegment b = a.allocate(len + 1);
            Native.check(Native.call(Native.actorAbiJson, sys, actor, b, len + 1, n), "abi_json");
            return b.getString(0);
        }
    }

    @Override
    public synchronized void close() {
        if (closed) return;
        closed = true;
        if (nativeHost != null) NativeImage.destroyHost(nativeHost);
        nativeHost = null;
        try {
            Native.systemDestroy.invokeExact(sys);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }
}
