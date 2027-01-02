using System.Reflection;
using System.Runtime.InteropServices;

namespace Atto.Actors;

/// <summary>Source-generated P/Invoke (NativeAOT-safe) over src/include/atto/actor.h. No reverse P/Invoke is used.</summary>
internal static unsafe partial class Native
{
    private const string Lib = "atto_actor";

    static Native()
    {
        NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, Resolve);
    }

    private static IntPtr Resolve(string name, Assembly asm, DllImportSearchPath? path)
    {
        if (name != Lib) return IntPtr.Zero;
        var env = Environment.GetEnvironmentVariable("ATTO_ACTOR_LIB");
        if (env is not null) return NativeLibrary.Load(env);
        var file = OperatingSystem.IsMacOS() ? "libatto_actor.dylib" : OperatingSystem.IsWindows() ? "atto_actor.dll" : "libatto_actor.so";
        var root = Environment.GetEnvironmentVariable("ATTO_ROOT");
        for (var dir = root ?? AppContext.BaseDirectory; dir is not null; dir = Path.GetDirectoryName(dir))
        {
            var candidate = Path.Combine(dir, "build", file);
            if (File.Exists(candidate)) return NativeLibrary.Load(candidate);
        }
        return IntPtr.Zero; // fall back to the default search
    }

    internal static void Init() { } // forces the static constructor

    [LibraryImport(Lib)] internal static partial uint atto_abi_version();
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_system_create(uint abi, string substrate, ulong budget, out IntPtr sys);
    [LibraryImport(Lib)] internal static partial void atto_system_destroy(IntPtr sys);
    [LibraryImport(Lib)] internal static partial int atto_system_stats(IntPtr sys, out ulong reserved, out ulong committed, out uint live);
    [LibraryImport(Lib)] internal static partial int atto_protocol_create(out IntPtr p);
    [LibraryImport(Lib)] internal static partial void atto_protocol_destroy(IntPtr p);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_protocol_receives(IntPtr p, string type, string kind);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_protocol_sends(IntPtr p, string type, string kind);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_protocol_answers(IntPtr p, string request, string answer);
    [LibraryImport(Lib)] internal static partial int atto_protocol_state(IntPtr p, uint version);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_protocol_field(IntPtr p, string name, string kind, uint offset);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_actor_spawn(IntPtr sys, string name, string lang, IntPtr p, byte* init, uint initLen, ulong maxHeap, uint mailbox, out ulong id);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_protocol_on_start(IntPtr p, string kind);
    [LibraryImport(Lib)] internal static partial int atto_protocol_on_stop(IntPtr p);
    [LibraryImport(Lib)] internal static partial int atto_value_validate(byte* buf, uint len);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_ask(IntPtr sys, ulong to, string type, byte* payload, uint len, out ulong ask);
    [LibraryImport(Lib)] internal static partial int atto_ask_poll(IntPtr sys, ulong ask, out int outcome, byte* tb, uint tcap, out uint tlen, byte* pb, uint pcap, out uint plen);
    [LibraryImport(Lib)] internal static partial IntPtr atto_ask_kind(IntPtr sys, ulong ask);
    [LibraryImport(Lib)] internal static partial int atto_ask_cancel(IntPtr sys, ulong ask);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_turn_reply(IntPtr sys, ulong turn, string type, byte* payload, uint len);
    [LibraryImport(Lib)] internal static partial int atto_actor_stop(IntPtr sys, ulong actor);
    [LibraryImport(Lib)] internal static partial int atto_actor_state(IntPtr sys, ulong actor, out int state);
    [LibraryImport(Lib)] internal static partial int atto_actor_upgrade(IntPtr sys, ulong actor, IntPtr p);
    [LibraryImport(Lib)] internal static partial int atto_actor_upgrade_limit(IntPtr sys, ulong actor, long waitMs);
    [LibraryImport(Lib)] internal static partial int atto_actor_abi_json(IntPtr sys, ulong actor, byte* buf, uint cap, out uint len);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_send(IntPtr sys, ulong to, string type, byte* payload, uint len);
    [LibraryImport(Lib)] internal static partial int atto_next_turn(IntPtr sys, out ulong turn);
    [LibraryImport(Lib)] internal static partial int atto_turn_info(IntPtr sys, ulong turn, out ulong actor, out ulong sender, out int kind);
    [LibraryImport(Lib)] internal static partial int atto_turn_message(IntPtr sys, ulong turn, byte* tb, uint tcap, out uint tlen, byte* pb, uint pcap, out uint plen);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_turn_send(IntPtr sys, ulong turn, ulong to, string type, byte* payload, uint len);
    [LibraryImport(Lib)] internal static partial int atto_turn_end(IntPtr sys, ulong turn, int outcome);
    [LibraryImport(Lib)] internal static partial int atto_host_recv(IntPtr sys, out ulong sender, byte* tb, uint tcap, out uint tlen, byte* pb, uint pcap, out uint plen);
    [LibraryImport(Lib)] internal static partial int atto_next_control(IntPtr sys, out ulong actor, out int kind, out int detail);
    [LibraryImport(Lib)] internal static partial int atto_heap_alloc(IntPtr sys, ulong turn, uint size, out uint off);
    [LibraryImport(Lib)] internal static partial int atto_heap_read(IntPtr sys, ulong turn, uint off, byte* buf, uint len);
    [LibraryImport(Lib)] internal static partial int atto_heap_write(IntPtr sys, ulong turn, uint off, byte* buf, uint len);
    [LibraryImport(Lib)] internal static partial int atto_heap_get_i64(IntPtr sys, ulong turn, uint off, out long v);
    [LibraryImport(Lib)] internal static partial int atto_heap_set_i64(IntPtr sys, ulong turn, uint off, long v);
    [LibraryImport(Lib)] internal static partial int atto_heap_get_f64(IntPtr sys, ulong turn, uint off, out double v);
    [LibraryImport(Lib)] internal static partial int atto_heap_set_f64(IntPtr sys, ulong turn, uint off, double v);
    [LibraryImport(Lib)] internal static partial int atto_heap_get_bool(IntPtr sys, ulong turn, uint off, out byte v);
    [LibraryImport(Lib)] internal static partial int atto_heap_set_bool(IntPtr sys, ulong turn, uint off, byte v);
    [LibraryImport(Lib)] internal static partial int atto_turn_ticket(IntPtr sys, ulong turn, out ulong ticket);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_wake(IntPtr sys, ulong ticket, string type, byte* payload, uint len);
    [LibraryImport(Lib)] internal static partial int atto_ticket_cancel(IntPtr sys, ulong ticket);

    // Compiled Atto actors (atto/native_image.h). Bound on first use; not in the Windows library.
    [StructLayout(LayoutKind.Sequential)]
    internal struct NativeOptions
    {
        public uint Size, MailboxCapacity;
        public ulong MaxHeapBytes;
        public IntPtr MessageType, ReplyType, FieldNames;
    }

    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_native_image_load(string path, byte* sha256, string actorType, out IntPtr image);
    [LibraryImport(Lib)] internal static partial void atto_native_image_release(IntPtr image);
    [LibraryImport(Lib)] internal static partial int atto_native_image_describe(IntPtr image, byte* manifest, uint length);
    [LibraryImport(Lib)] internal static partial int atto_native_host_create(IntPtr sys, out IntPtr host);
    [LibraryImport(Lib)] internal static partial void atto_native_host_destroy(IntPtr host);
    [LibraryImport(Lib, StringMarshalling = StringMarshalling.Utf8)] internal static partial int atto_native_spawn(IntPtr host, IntPtr image, string name, NativeOptions* options, out ulong id);
    [LibraryImport(Lib)] internal static partial int atto_native_publish(IntPtr host, ulong actor, IntPtr image);
    [LibraryImport(Lib)] internal static partial int atto_native_run_turn(IntPtr host, ulong turn);
}
