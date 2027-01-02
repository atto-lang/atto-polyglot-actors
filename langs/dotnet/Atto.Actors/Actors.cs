using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Text;

namespace Atto.Actors;

public static class Status
{
    public const int Ok = 0, Idle = 1, InvalidArg = -1, AbiMismatch = -2, NoSuchActor = -3, Stale = -4,
        NotInTurn = -5, Protocol = -6, Payload = -7, Budget = -8, Admission = -9, Bounds = -10,
        MailboxFull = -11, Buffer = -12, Ticket = -13, State = -14, GuestFault = -15, NoMemory = -16, NoReply = -17, Timeout = -18;
    public const int Running = 1, Failed = 2, Stopped = 3;
    public const int ControlFailed = 1, ControlStopped = 2, ControlDeadLetter = 3, ControlUpgraded = 4, ControlRolledBack = 5;
    public const ulong Host = 0;
}

public sealed class AttoException(int status, string what) : Exception($"{what}: status {status}")
{
    public int Status { get; } = status;
    internal static void Check(int st, string what) { if (st != Actors.Status.Ok) throw new AttoException(st, what); }
}

/// <summary>Canonical v1 scalar interchange: little-endian, bool is exactly 0/1.</summary>
public static class Codec
{
    public static byte[] Encode(string? kind, object? v) => kind switch
    {
        null => v as byte[] ?? [],          // undeclared: the core rejects it
        "unit" => [],
        "bool" => [(byte)((bool)v! ? 1 : 0)],
        "i64" => Le(b => BinaryPrimitives.WriteInt64LittleEndian(b, Convert.ToInt64(v))),
        "f64" => Le(b => BinaryPrimitives.WriteDoubleLittleEndian(b, Convert.ToDouble(v))),
        "utf8" => Encoding.UTF8.GetBytes((string)v!),
        "value" => Values.Encode(v),
        _ => (byte[])v!,
    };

    public static object? Decode(string kind, byte[] b) => kind switch
    {
        "unit" => null,
        "bool" => b[0] == 1,
        "i64" => BinaryPrimitives.ReadInt64LittleEndian(b),
        "f64" => BinaryPrimitives.ReadDoubleLittleEndian(b),
        "utf8" => Encoding.UTF8.GetString(b),
        "value" => Values.Decode(b),
        _ => b,
    };

    private static byte[] Le(Action<byte[]> w) { var b = new byte[8]; w(b); return b; }
}

/// <summary>An actor id carried inside a value: an address for mail, not authority.</summary>
public readonly record struct ActorRef(ulong Id);

/// <summary>
/// Structured values ("value" kind; canonical encoding in actor.h). Mapping: null, bool,
/// long/int (i64), double (f64), string, byte[] (bytes), IList (list),
/// IDictionary with string keys (map; decoded in canonical key order), ActorRef (actor).
/// </summary>
public static unsafe class Values
{
    public static byte[] Encode(object? v)
    {
        var o = new MemoryStream();
        Write(o, v);
        return o.ToArray();
    }

    private static void U32(Stream o, int n) { Span<byte> b = stackalloc byte[4]; BinaryPrimitives.WriteUInt32LittleEndian(b, (uint)n); o.Write(b); }

    private static void Write(Stream o, object? v)
    {
        Span<byte> e = stackalloc byte[8];
        switch (v)
        {
            case null: o.WriteByte(0); break;
            case bool b: o.WriteByte(1); o.WriteByte((byte)(b ? 1 : 0)); break;
            case ActorRef a: o.WriteByte(8); BinaryPrimitives.WriteUInt64LittleEndian(e, a.Id); o.Write(e); break;
            case long or int or short or sbyte: o.WriteByte(2); BinaryPrimitives.WriteInt64LittleEndian(e, Convert.ToInt64(v)); o.Write(e); break;
            case double or float: o.WriteByte(3); BinaryPrimitives.WriteDoubleLittleEndian(e, Convert.ToDouble(v)); o.Write(e); break;
            case string s: { var b = Encoding.UTF8.GetBytes(s); o.WriteByte(4); U32(o, b.Length); o.Write(b); break; }
            case byte[] b: o.WriteByte(5); U32(o, b.Length); o.Write(b); break;
            case System.Collections.IDictionary m:
            {
                var es = new List<(byte[] K, object? V)>();
                foreach (System.Collections.DictionaryEntry de in m) es.Add((Encoding.UTF8.GetBytes((string)de.Key), de.Value));
                es.Sort((x, y) => x.K.AsSpan().SequenceCompareTo(y.K));   // unsigned bytewise
                o.WriteByte(7); U32(o, es.Count);
                foreach (var (k, x) in es) { U32(o, k.Length); o.Write(k); Write(o, x); }
                break;
            }
            case System.Collections.IList l:
                o.WriteByte(6); U32(o, l.Count);
                foreach (var x in l) Write(o, x);
                break;
            default: throw new ArgumentException($"cannot encode {v.GetType()} as an atto value");
        }
    }

    /// <summary>Validates with the core, then decodes.</summary>
    public static object? Decode(byte[] b)
    {
        fixed (byte* p = b) AttoException.Check(Native.atto_value_validate(b.Length == 0 ? null : p, (uint)b.Length), "value");
        var pos = 0;
        return Read(b, ref pos);
    }

    private static object? Read(byte[] b, ref int p)
    {
        var tag = b[p++];
        switch (tag)
        {
            case 0: return null;
            case 1: return b[p++] == 1;
            case 2: { var v = BinaryPrimitives.ReadInt64LittleEndian(b.AsSpan(p)); p += 8; return v; }
            case 3: { var v = BinaryPrimitives.ReadDoubleLittleEndian(b.AsSpan(p)); p += 8; return v; }
            case 8: { var v = new ActorRef(BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(p))); p += 8; return v; }
        }
        var n = (int)BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(p)); p += 4;
        switch (tag)
        {
            case 4: { var s = Encoding.UTF8.GetString(b, p, n); p += n; return s; }
            case 5: { var r = b.AsSpan(p, n).ToArray(); p += n; return r; }
            case 6: { var l = new List<object?>(n); for (var i = 0; i < n; i++) l.Add(Read(b, ref p)); return l; }
            default:
            {
                var m = new Dictionary<string, object?>(n);
                for (var i = 0; i < n; i++)
                {
                    var kl = (int)BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(p)); p += 4;
                    var k = Encoding.UTF8.GetString(b, p, kl); p += kl;
                    m[k] = Read(b, ref p);
                }
                return m;
            }
        }
    }
}

/// <summary>Language-neutral protocol + state schema. Copied by the runtime at spawn.</summary>
public sealed class Protocol : IDisposable
{
    internal readonly IntPtr Ptr;
    internal readonly Dictionary<string, string> ReceivesKinds = new(), SendsKinds = new();
    internal readonly Dictionary<string, uint> Fields = new();
    internal string? StartKind;

    public Protocol()
    {
        Native.Init();
        AttoException.Check(Native.atto_protocol_create(out Ptr), "protocol_create");
    }

    /// <summary>Only what Send, Ask and Call need to know about a compiled actor's messages.</summary>
    internal Protocol(string message, string? reply)
    {
        _disposed = true;
        ReceivesKinds[message] = "i64";
        SendsKinds[reply ?? "Reply"] = "i64";
    }

    public Protocol Receives(string type, string kind) { AttoException.Check(Native.atto_protocol_receives(Ptr, type, kind), type); ReceivesKinds[type] = kind; return this; }
    public Protocol Sends(string type, string kind) { AttoException.Check(Native.atto_protocol_sends(Ptr, type, kind), type); SendsKinds[type] = kind; return this; }
    /// <summary>Declares the possible answers of a request. A reply of another type is refused, and an upgrade
    /// that changes the answers lets the old handler finish the requests it was sent.</summary>
    public Protocol Answers(string request, params string[] types)
    {
        foreach (var t in types) AttoException.Check(Native.atto_protocol_answers(Ptr, request, t), $"answers {request} -> {t}");
        return this;
    }
    public Protocol State(uint version) { AttoException.Check(Native.atto_protocol_state(Ptr, version), "state"); return this; }
    public Protocol Field(string name, string kind, uint offset) { AttoException.Check(Native.atto_protocol_field(Ptr, name, kind, offset), name); Fields[name] = offset; return this; }

    /// <summary>First turn is a START turn carrying the spawn init (checked against kind).</summary>
    public Protocol OnStart(string kind) { AttoException.Check(Native.atto_protocol_on_start(Ptr, kind), "on_start"); StartKind = kind; return this; }
    /// <summary>Stop runs a final STOP turn whose sends are committed.</summary>
    public Protocol OnStop() { AttoException.Check(Native.atto_protocol_on_stop(Ptr), "on_stop"); return this; }

    private bool _disposed;
    public void Dispose() { if (!_disposed) { _disposed = true; Native.atto_protocol_destroy(Ptr); } }
}

/// <summary>One turn of one actor; valid only inside its handler.</summary>
public sealed unsafe class Turn
{
    private readonly IntPtr _s;
    private readonly ulong _t;
    internal readonly Protocol Protocol;
    public ulong Self { get; }
    public ulong Sender { get; }
    public int Kind { get; }
    public string Type { get; }
    public byte[] Payload { get; }
    public bool IsMigration => Kind == 1;
    public bool IsStart => Kind == 2;
    public bool IsStop => Kind == 3;

    internal Turn(Runtime rt, ulong t)
    {
        _s = rt.Sys; _t = t;
        AttoException.Check(Native.atto_turn_info(_s, t, out var self, out var sender, out var kind), "turn_info");
        Self = self; Sender = sender; Kind = kind;
        AttoException.Check(Native.atto_turn_message(_s, t, null, 0, out var tl, null, 0, out var pl), "turn_message");
        var tb = new byte[tl + 1];
        Payload = new byte[pl];
        fixed (byte* tp = tb) fixed (byte* pp = Payload)
            AttoException.Check(Native.atto_turn_message(_s, t, tp, tl + 1, out tl, pp, pl, out pl), "turn_message");
        Type = Encoding.UTF8.GetString(tb, 0, (int)tl);
        if (IsMigration) rt.BeginMigration(Self);
        Protocol = rt.ProtocolOf(Self);
    }

    public object? Value => Codec.Decode(Kind switch { 1 => "i64", 2 => Protocol.StartKind!, 3 => "unit", _ => Protocol.ReceivesKinds[Type] }, Payload);

    public void Send(ulong to, string type, object? value = null)
    {
        var b = Codec.Encode(Protocol.SendsKinds.GetValueOrDefault(type), value);
        fixed (byte* p = b) AttoException.Check(Native.atto_turn_send(_s, _t, to, type, b.Length == 0 ? null : p, (uint)b.Length), "turn_send " + type);
    }

    /// <summary>Answers an ask (at most once), or sends back to the sender for ordinary mail.</summary>
    public void Reply(string type, object? value = null)
    {
        var b = Codec.Encode(Protocol.SendsKinds.GetValueOrDefault(type), value);
        fixed (byte* p = b) AttoException.Check(Native.atto_turn_reply(_s, _t, type, b.Length == 0 ? null : p, (uint)b.Length), "turn_reply " + type);
    }

    private uint Off(string f) => Protocol.Fields.TryGetValue(f, out var o) ? o : throw new AttoException(Status.InvalidArg, "no field " + f);
    public long GetI64(string f) { AttoException.Check(Native.atto_heap_get_i64(_s, _t, Off(f), out var v), "heap_get_i64"); return v; }
    public void SetI64(string f, long v) => AttoException.Check(Native.atto_heap_set_i64(_s, _t, Off(f), v), "heap_set_i64");
    public double GetF64(string f) { AttoException.Check(Native.atto_heap_get_f64(_s, _t, Off(f), out var v), "heap_get_f64"); return v; }
    public void SetF64(string f, double v) => AttoException.Check(Native.atto_heap_set_f64(_s, _t, Off(f), v), "heap_set_f64");
    public bool GetBool(string f) { AttoException.Check(Native.atto_heap_get_bool(_s, _t, Off(f), out var v), "heap_get_bool"); return v == 1; }
    public void SetBool(string f, bool v) => AttoException.Check(Native.atto_heap_set_bool(_s, _t, Off(f), (byte)(v ? 1 : 0)), "heap_set_bool");
    public uint Alloc(uint size) { AttoException.Check(Native.atto_heap_alloc(_s, _t, size, out var o), "heap_alloc"); return o; }

    public byte[] Read(uint off, uint len)
    {
        var b = new byte[len];
        fixed (byte* p = b) AttoException.Check(Native.atto_heap_read(_s, _t, off, p, len), "heap_read");
        return b;
    }

    public void Write(uint off, byte[] data)
    {
        fixed (byte* p = data) AttoException.Check(Native.atto_heap_write(_s, _t, off, p, (uint)data.Length), "heap_write");
    }

    public Ticket Ticket()
    {
        AttoException.Check(Native.atto_turn_ticket(_s, _t, out var k), "turn_ticket");
        return new Ticket(_s, k, Protocol);
    }
}

/// <summary>One-shot wake ticket; Wake may be called from any thread.</summary>
public sealed unsafe class Ticket
{
    private readonly IntPtr _s;
    private readonly Protocol _p;
    public ulong Id { get; }
    internal Ticket(IntPtr s, ulong id, Protocol p) { _s = s; Id = id; _p = p; }

    public void Wake(string type, object? value = null)
    {
        var b = Codec.Encode(_p.ReceivesKinds.GetValueOrDefault(type), value);
        fixed (byte* p = b) AttoException.Check(Native.atto_wake(_s, Id, type, b.Length == 0 ? null : p, (uint)b.Length), "wake " + type);
    }

    public void Cancel() => AttoException.Check(Native.atto_ticket_cancel(_s, Id), "ticket_cancel");
}

public readonly record struct Message(ulong Sender, string Type, byte[] Payload);
public readonly record struct Reply(string? Type, object? Value);

/// <summary>A one-shot reply ticket, settled exactly once by the core.</summary>
public sealed unsafe class Ask
{
    private readonly Runtime _rt;
    public ulong Id { get; }
    internal Ask(Runtime rt, ulong id) { _rt = rt; Id = id; }

    /// <summary>null while pending; the reply once settled; throws AttoException on any other outcome.</summary>
    public Reply? Poll()
    {
        var st = Native.atto_ask_poll(_rt.Sys, Id, out var outcome, null, 0, out var tl, null, 0, out var pl);
        if (st == Status.Idle) return null;
        if (st == Status.Buffer)
        {
            var tb = new byte[tl + 1];
            var pb = new byte[pl];
            var kind = Marshal.PtrToStringUTF8(Native.atto_ask_kind(_rt.Sys, Id)) ?? "bytes"; // the actor may have been upgraded since
            fixed (byte* tp = tb) fixed (byte* pp = pb)
                AttoException.Check(Native.atto_ask_poll(_rt.Sys, Id, out outcome, tp, tl + 1, out tl, pp, pl, out pl), "ask_poll");
            var type = Encoding.UTF8.GetString(tb, 0, (int)tl);
            return new Reply(type, Codec.Decode(kind, pb));
        }
        AttoException.Check(st, "ask_poll");
        AttoException.Check(outcome, "ask");
        return new Reply(null, null);
    }

    public void Cancel() => AttoException.Check(Native.atto_ask_cancel(_rt.Sys, Id), "ask_cancel");
}
public readonly record struct Control(ulong Actor, int Kind, int Detail);

/// <summary>
/// An atto system driven from .NET. A handler that throws ends its turn with
/// ATTO_E_GUEST_FAULT; no exception unwinds into C.
/// </summary>
public sealed unsafe class Runtime : IDisposable
{
    public const uint AbiMajor = 1;
    internal readonly IntPtr Sys;
    private readonly Dictionary<ulong, (Action<Turn> Handler, Protocol Protocol)> _actors = new();
    private readonly Dictionary<ulong, (Action<Turn>, Protocol)> _previous = new();
    private readonly Dictionary<ulong, (Action<Turn>, Protocol)> _pending = new(); // waits for its MIGRATE turn
    private readonly HashSet<ulong> _natives = new(); // compiled actors
    private IntPtr _nativeHost;                       // created with the first one

    public Runtime(string substrate = "clr", ulong tenantBudget = 64UL << 20)
    {
        Native.Init();
        AttoException.Check(Native.atto_system_create(AbiMajor, substrate, tenantBudget, out Sys), "system_create");
    }

    public static uint AbiVersion { get { Native.Init(); return Native.atto_abi_version(); } }

    internal Protocol ProtocolOf(ulong id) => _actors[id].Protocol;
    internal Protocol? TryProtocolOf(ulong id) => _actors.TryGetValue(id, out var a) ? a.Protocol : null;

    /// <param name="init">The START payload when the protocol declares OnStart.</param>
    public ulong Spawn(string name, Protocol p, Action<Turn> handler, ulong maxHeap = 64 << 10, uint mailbox = 0,
                       string language = "csharp", object? init = null)
    {
        var ib = p.StartKind is null ? [] : Codec.Encode(p.StartKind, init);
        ulong id;
        fixed (byte* ip = ib)
            AttoException.Check(Native.atto_actor_spawn(Sys, name, language, p.Ptr, ib.Length == 0 ? null : ip, (uint)ib.Length,
                                                        maxHeap, mailbox, out id), "spawn " + name);
        _actors[id] = (handler, p);
        return id;
    }

    public NativeImage LoadImage(string path, string actorType, byte[]? sha256 = null, string? manifest = null) =>
        new(path, actorType, sha256, manifest);

    /// <summary>
    /// Run a compiled actor. It takes long messages of type <paramref name="message"/> and answers with longs of
    /// type <paramref name="reply"/>. An image loaded with its .attoabi file knows whether it
    /// replies; reply is then "Reply" unless named. Without that file, leave reply out if it never sends: a call
    /// then fails with NoReply instead of returning a made-up 0.
    /// </summary>
    public ulong SpawnNative(string name, NativeImage image, string message = "Message", string? reply = null,
                             ulong maxHeap = 64 << 10, uint mailbox = 0)
    {
        if (_nativeHost == IntPtr.Zero)
            AttoException.Check(Native.atto_native_host_create(Sys, out _nativeHost), "native_host_create");
        var o = new Native.NativeOptions
        {
            Size = (uint)sizeof(Native.NativeOptions), MailboxCapacity = mailbox, MaxHeapBytes = maxHeap,
            MessageType = Marshal.StringToCoTaskMemUTF8(message), ReplyType = Marshal.StringToCoTaskMemUTF8(reply),
        };
        ulong id;
        try
        {
            AttoException.Check(Native.atto_native_spawn(_nativeHost, image.Ptr, name, &o, out id), "SpawnNative " + name);
        }
        finally
        {
            Marshal.FreeCoTaskMem(o.MessageType);
            Marshal.FreeCoTaskMem(o.ReplyType);
        }
        GC.KeepAlive(image);
        _actors[id] = (_ => throw new InvalidOperationException("compiled actor"), new Protocol(message, reply));
        _natives.Add(id);
        return id;
    }

    /// <summary>
    /// Give a live compiled actor new code between two of its turns. State, mailbox and id stay. Fails with State if
    /// no rule can convert its state, or while an earlier migration still waits. A failed migration keeps the old
    /// state and code.
    /// </summary>
    public void Publish(ulong actor, NativeImage image)
    {
        if (!_natives.Contains(actor)) throw new AttoException(Status.NoSuchActor, "Publish: not a native actor");
        AttoException.Check(Native.atto_native_publish(_nativeHost, actor, image.Ptr), "Publish");
        GC.KeepAlive(image);
    }

    /// <summary>Hot upgrade. The old handler first finishes mail that only the old protocol can read.
    /// Then handler gets the MIGRATE turn and all later mail. Until then, a send that only one of the
    /// two protocols can read throws.</summary>
    public void Upgrade(ulong actor, Protocol next, Action<Turn> handler)
    {
        if (_natives.Contains(actor)) throw new AttoException(Status.State, "Upgrade: use Publish for a native actor");
        AttoException.Check(Native.atto_actor_upgrade(Sys, actor, next.Ptr), "upgrade");
        _pending[actor] = (handler, next);
    }

    /// <summary>Rolls a waiting upgrade back if its MIGRATE turn has not started in waitMs from now, or at once
    /// for 0. The old handler keeps all mail, and Controls reports ControlRolledBack with Timeout.
    /// Throws State if no upgrade waits.</summary>
    public void UpgradeLimit(ulong actor, long waitMs) =>
        AttoException.Check(Native.atto_actor_upgrade_limit(Sys, actor, waitMs), "UpgradeLimit");

    internal void BeginMigration(ulong actor)
    {
        if (!_pending.Remove(actor, out var next)) return;
        _previous[actor] = _actors[actor];
        _actors[actor] = next;
    }

    public void Send(ulong to, string type, object? value = null) =>
        SendRaw(to, type, Codec.Encode(_actors.TryGetValue(to, out var a) ? a.Protocol.ReceivesKinds.GetValueOrDefault(type) : null, value));

    /// <summary>Request with a one-shot reply ticket; see Call for the blocking form.</summary>
    public Ask Ask(ulong to, string type, object? value = null)
    {
        var b = Codec.Encode(TryProtocolOf(to)?.ReceivesKinds.GetValueOrDefault(type), value);
        ulong k;
        fixed (byte* p = b) AttoException.Check(Native.atto_ask(Sys, to, type, b.Length == 0 ? null : p, (uint)b.Length, out k), "ask " + type);
        return new Ask(this, k);
    }

    /// <summary>Ask, then run turns on this thread until it settles.</summary>
    public Reply Call(ulong to, string type, object? value = null)
    {
        var a = Ask(to, type, value);
        for (;;)
        {
            if (a.Poll() is { } r) return r;
            if (!RunOnce()) throw new AttoException(Status.State, "call: idle before the ask settled");
        }
    }

    public void SendRaw(ulong to, string type, byte[] b)
    {
        fixed (byte* p = b) AttoException.Check(Native.atto_send(Sys, to, type, b.Length == 0 ? null : p, (uint)b.Length), "send " + type);
    }

    public void Stop(ulong actor) => AttoException.Check(Native.atto_actor_stop(Sys, actor), "stop");
    public int State(ulong actor) { AttoException.Check(Native.atto_actor_state(Sys, actor, out var s), "state"); return s; }

    public bool RunOnce()
    {
        var st = Native.atto_next_turn(Sys, out var t);
        if (st == Status.Idle) return false;
        AttoException.Check(st, "next_turn");
        if (_nativeHost != IntPtr.Zero)
        {
            st = Native.atto_native_run_turn(_nativeHost, t);
            if (st != Status.NoSuchActor) { AttoException.Check(st, "native_run_turn"); return true; } // else it is ours
        }
        int outcome = Status.Ok;
        ulong actor = 0;
        var migrating = false;
        try
        {
            var turn = new Turn(this, t);
            actor = turn.Self;
            migrating = turn.IsMigration;
            _actors[actor].Handler(turn);
        }
        catch (Exception)
        {
            outcome = Status.GuestFault;
        }
        AttoException.Check(Native.atto_turn_end(Sys, t, outcome), "turn_end");
        if (migrating && _previous.Remove(actor, out var prev) && outcome != Status.Ok) _actors[actor] = prev;
        return true;
    }

    public int Run() { var n = 0; while (RunOnce()) n++; return n; }

    public Message? Recv()
    {
        var st = Native.atto_host_recv(Sys, out var sender, null, 0, out var tl, null, 0, out var pl);
        if (st == Status.Idle) return null;
        if (st != Status.Buffer) AttoException.Check(st, "host_recv");
        var tb = new byte[tl + 1];
        var pb = new byte[pl];
        fixed (byte* tp = tb) fixed (byte* pp = pb)
            AttoException.Check(Native.atto_host_recv(Sys, out sender, tp, tl + 1, out tl, pp, pl, out pl), "host_recv");
        return new Message(sender, Encoding.UTF8.GetString(tb, 0, (int)tl), pb);
    }

    public List<Control> Controls()
    {
        var list = new List<Control>();
        while (Native.atto_next_control(Sys, out var a, out var k, out var d) == Status.Ok) list.Add(new Control(a, k, d));
        return list;
    }

    public (ulong Reserved, ulong Committed, uint Live) Stats()
    {
        AttoException.Check(Native.atto_system_stats(Sys, out var r, out var c, out var n), "stats");
        return (r, c, n);
    }

    public string AbiJson(ulong actor)
    {
        var st = Native.atto_actor_abi_json(Sys, actor, null, 0, out var n);
        if (st != Status.Buffer) AttoException.Check(st, "abi_json");
        var b = new byte[n + 1];
        fixed (byte* p = b) AttoException.Check(Native.atto_actor_abi_json(Sys, actor, p, n + 1, out n), "abi_json");
        return Encoding.UTF8.GetString(b, 0, (int)n);
    }

    private bool _disposed;
    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        if (_nativeHost != IntPtr.Zero) Native.atto_native_host_destroy(_nativeHost);
        Native.atto_system_destroy(Sys);
    }
}
