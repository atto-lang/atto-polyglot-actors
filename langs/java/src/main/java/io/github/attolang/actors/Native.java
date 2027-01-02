package io.github.attolang.actors;

import java.lang.foreign.*;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;

import static java.lang.foreign.ValueLayout.*;

/** FFM downcalls into libatto_actor. Upcalls are never used: the runtime never calls Java. */
final class Native {
    private Native() {}

    static final Linker LINKER = Linker.nativeLinker();
    static final SymbolLookup LIB = SymbolLookup.libraryLookup(libraryPath(), Arena.global());

    static Path libraryPath() {
        String env = System.getenv("ATTO_ACTOR_LIB");
        if (env != null) return Path.of(env);
        String os = System.getProperty("os.name").toLowerCase();
        String name = os.contains("mac") ? "libatto_actor.dylib" : os.contains("win") ? "atto_actor.dll" : "libatto_actor.so";
        String root = System.getProperty("atto.root", "../..");
        return Path.of(root, "build", name).toAbsolutePath();
    }

    static MethodHandle fn(String name, MemoryLayout ret, MemoryLayout... args) {
        FunctionDescriptor d = ret == null ? FunctionDescriptor.ofVoid(args) : FunctionDescriptor.of(ret, args);
        return LINKER.downcallHandle(LIB.find(name).orElseThrow(() -> new UnsatisfiedLinkError(name)), d);
    }

    static final AddressLayout P = ADDRESS;
    static final MethodHandle abiVersion = fn("atto_abi_version", JAVA_INT);
    static final MethodHandle systemCreate = fn("atto_system_create", JAVA_INT, JAVA_INT, P, JAVA_LONG, P);
    static final MethodHandle systemDestroy = fn("atto_system_destroy", null, P);
    static final MethodHandle systemStats = fn("atto_system_stats", JAVA_INT, P, P, P, P);
    static final MethodHandle protocolCreate = fn("atto_protocol_create", JAVA_INT, P);
    static final MethodHandle protocolDestroy = fn("atto_protocol_destroy", null, P);
    static final MethodHandle protocolReceives = fn("atto_protocol_receives", JAVA_INT, P, P, P);
    static final MethodHandle protocolSends = fn("atto_protocol_sends", JAVA_INT, P, P, P);
    static final MethodHandle protocolAnswers = fn("atto_protocol_answers", JAVA_INT, P, P, P);
    static final MethodHandle protocolState = fn("atto_protocol_state", JAVA_INT, P, JAVA_INT);
    static final MethodHandle protocolField = fn("atto_protocol_field", JAVA_INT, P, P, P, JAVA_INT);
    static final MethodHandle actorSpawn = fn("atto_actor_spawn", JAVA_INT, P, P, P, P, P, JAVA_INT, JAVA_LONG, JAVA_INT, P);
    static final MethodHandle protocolOnStart = fn("atto_protocol_on_start", JAVA_INT, P, P);
    static final MethodHandle protocolOnStop = fn("atto_protocol_on_stop", JAVA_INT, P);
    static final MethodHandle valueValidate = fn("atto_value_validate", JAVA_INT, P, JAVA_INT);
    static final MethodHandle ask = fn("atto_ask", JAVA_INT, P, JAVA_LONG, P, P, JAVA_INT, P);
    static final MethodHandle askPoll = fn("atto_ask_poll", JAVA_INT, P, JAVA_LONG, P, P, JAVA_INT, P, P, JAVA_INT, P);
    static final MethodHandle askKind = fn("atto_ask_kind", P, P, JAVA_LONG);
    static final MethodHandle askCancel = fn("atto_ask_cancel", JAVA_INT, P, JAVA_LONG);
    static final MethodHandle turnReply = fn("atto_turn_reply", JAVA_INT, P, JAVA_LONG, P, P, JAVA_INT);
    static final MethodHandle actorStop = fn("atto_actor_stop", JAVA_INT, P, JAVA_LONG);
    static final MethodHandle actorState = fn("atto_actor_state", JAVA_INT, P, JAVA_LONG, P);
    static final MethodHandle actorUpgrade = fn("atto_actor_upgrade", JAVA_INT, P, JAVA_LONG, P);
    static final MethodHandle actorUpgradeLimit = fn("atto_actor_upgrade_limit", JAVA_INT, P, JAVA_LONG, JAVA_LONG);
    static final MethodHandle actorAbiJson = fn("atto_actor_abi_json", JAVA_INT, P, JAVA_LONG, P, JAVA_INT, P);
    static final MethodHandle send = fn("atto_send", JAVA_INT, P, JAVA_LONG, P, P, JAVA_INT);
    static final MethodHandle nextTurn = fn("atto_next_turn", JAVA_INT, P, P);
    static final MethodHandle turnInfo = fn("atto_turn_info", JAVA_INT, P, JAVA_LONG, P, P, P);
    static final MethodHandle turnMessage = fn("atto_turn_message", JAVA_INT, P, JAVA_LONG, P, JAVA_INT, P, P, JAVA_INT, P);
    static final MethodHandle turnSend = fn("atto_turn_send", JAVA_INT, P, JAVA_LONG, JAVA_LONG, P, P, JAVA_INT);
    static final MethodHandle turnEnd = fn("atto_turn_end", JAVA_INT, P, JAVA_LONG, JAVA_INT);
    static final MethodHandle hostRecv = fn("atto_host_recv", JAVA_INT, P, P, P, JAVA_INT, P, P, JAVA_INT, P);
    static final MethodHandle nextControl = fn("atto_next_control", JAVA_INT, P, P, P, P);
    static final MethodHandle heapAlloc = fn("atto_heap_alloc", JAVA_INT, P, JAVA_LONG, JAVA_INT, P);
    static final MethodHandle heapRead = fn("atto_heap_read", JAVA_INT, P, JAVA_LONG, JAVA_INT, P, JAVA_INT);
    static final MethodHandle heapWrite = fn("atto_heap_write", JAVA_INT, P, JAVA_LONG, JAVA_INT, P, JAVA_INT);
    static final MethodHandle heapGetI64 = fn("atto_heap_get_i64", JAVA_INT, P, JAVA_LONG, JAVA_INT, P);
    static final MethodHandle heapSetI64 = fn("atto_heap_set_i64", JAVA_INT, P, JAVA_LONG, JAVA_INT, JAVA_LONG);
    static final MethodHandle heapGetF64 = fn("atto_heap_get_f64", JAVA_INT, P, JAVA_LONG, JAVA_INT, P);
    static final MethodHandle heapSetF64 = fn("atto_heap_set_f64", JAVA_INT, P, JAVA_LONG, JAVA_INT, JAVA_DOUBLE);
    static final MethodHandle heapGetBool = fn("atto_heap_get_bool", JAVA_INT, P, JAVA_LONG, JAVA_INT, P);
    static final MethodHandle heapSetBool = fn("atto_heap_set_bool", JAVA_INT, P, JAVA_LONG, JAVA_INT, JAVA_BYTE);
    static final MethodHandle turnTicket = fn("atto_turn_ticket", JAVA_INT, P, JAVA_LONG, P);
    static final MethodHandle wake = fn("atto_wake", JAVA_INT, P, JAVA_LONG, P, P, JAVA_INT);
    static final MethodHandle ticketCancel = fn("atto_ticket_cancel", JAVA_INT, P, JAVA_LONG);

    /** Invoke a downcall that returns atto_status; never lets a Throwable escape unchecked. */
    static int call(MethodHandle h, Object... args) {
        try {
            return (int) h.invokeWithArguments(args);
        } catch (Throwable t) {
            throw new IllegalStateException("downcall failed", t);
        }
    }

    /** The payload kind of the reply that waits to be polled. */
    static String askKind(MemorySegment sys, long ask) {
        try {
            MemorySegment kind = (MemorySegment) askKind.invokeExact(sys, ask);
            return kind.equals(MemorySegment.NULL) ? "bytes" : kind.reinterpret(Long.MAX_VALUE).getString(0);
        } catch (Throwable t) {
            throw new IllegalStateException("downcall failed", t);
        }
    }

    static void check(int status, String what) {
        if (status != Status.OK) throw new AttoException(status, what);
    }

    static MemorySegment bytes(Arena a, byte[] b) {
        return b == null || b.length == 0 ? MemorySegment.NULL : a.allocateFrom(JAVA_BYTE, b);
    }
}
