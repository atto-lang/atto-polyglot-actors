package io.github.attolang.actors;

import java.io.IOException;
import java.lang.foreign.Arena;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;

import static java.lang.foreign.ValueLayout.*;

/**
 * One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
 * native_image_stub.c. Any number of actors and runtimes can use it, also after it
 * is closed. Not available on Windows.
 *
 * <p>Native code is trusted: a crash in it takes the JVM down.
 */
public final class NativeImage implements AutoCloseable {
    /** Bound on first use, so a library without native images still runs Java actors. */
    static final class Calls {
        private Calls() {}
        static final MethodHandle load = Native.fn("atto_native_image_load", JAVA_INT, ADDRESS, ADDRESS, ADDRESS, ADDRESS);
        static final MethodHandle release = Native.fn("atto_native_image_release", null, ADDRESS);
        static final MethodHandle describe = Native.fn("atto_native_image_describe", JAVA_INT, ADDRESS, ADDRESS, JAVA_INT);
        static final MethodHandle hostCreate = Native.fn("atto_native_host_create", JAVA_INT, ADDRESS, ADDRESS);
        static final MethodHandle hostDestroy = Native.fn("atto_native_host_destroy", null, ADDRESS);
        static final MethodHandle spawn = Native.fn("atto_native_spawn", JAVA_INT, ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS);
        static final MethodHandle publish = Native.fn("atto_native_publish", JAVA_INT, ADDRESS, JAVA_LONG, ADDRESS);
        static final MethodHandle runTurn = Native.fn("atto_native_run_turn", JAVA_INT, ADDRESS, JAVA_LONG);
        /** struct atto_native_options. */
        static final MemoryLayout OPTIONS = MemoryLayout.structLayout(
            JAVA_INT, JAVA_INT, JAVA_LONG, ADDRESS, ADDRESS, ADDRESS);
    }

    private final MemorySegment ptr;
    private boolean closed;

    /**
     * @param sha256   32 bytes, or null. Any other file is refused before its code runs.
     *                 Take it from a trusted release record.
     * @param manifest a file the compiler wrote next to the image, or null. Either kind gives
     *                 the real field names. An .attoabi also says whether the actor replies.
     */
    public NativeImage(Path file, String actorType, byte[] sha256, Path manifest) throws IOException {
        if (sha256 != null && sha256.length != 32) throw new IllegalArgumentException("sha256 must be 32 bytes");
        if (!Files.isReadable(file)) throw new NoSuchFileException(file.toString());
        byte[] text = manifest == null ? null : Files.readAllBytes(manifest);
        try (Arena a = Arena.ofConfined()) {
            MemorySegment out = a.allocate(ADDRESS);
            Native.check(Native.call(Calls.load, a.allocateFrom(file.toString()), Native.bytes(a, sha256),
                a.allocateFrom(actorType), out), "loadImage " + file);
            ptr = out.get(ADDRESS, 0);
            if (text != null) {
                int st = Native.call(Calls.describe, ptr, Native.bytes(a, text), text.length);
                if (st != Status.OK) {
                    close();
                    throw new AttoException(st, "manifest " + manifest + " does not describe " + file);
                }
            }
        }
    }

    synchronized MemorySegment pointer() {
        if (closed) throw new IllegalStateException("native image is closed");
        return ptr;
    }

    static void destroyHost(MemorySegment host) { invoke(Calls.hostDestroy, host); }

    private static void invoke(MethodHandle h, MemorySegment p) {
        try {
            h.invokeExact(p);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    @Override
    public synchronized void close() {
        if (closed) return;
        closed = true;
        invoke(Calls.release, ptr);
    }
}
