using System.Buffers.Binary;
using System.Text;

namespace Atto.Actors;

public static class Status
{
    public const int Ok = 0, Idle = 1, InvalidArg = -1, AbiMismatch = -2, NoSuchActor = -3, Stale = -4,
        NotInTurn = -5, Protocol = -6, Payload = -7, Budget = -8, Admission = -9, Bounds = -10,
        MailboxFull = -11, Buffer = -12, Ticket = -13, State = -14, GuestFault = -15, NoMemory = -16;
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
        _ => (byte[])v!,
    };

    public static object? Decode(string kind, byte[] b) => kind switch
    {
        "unit" => null,
        "bool" => b[0] == 1,
        "i64" => BinaryPrimitives.ReadInt64LittleEndian(b),
        "f64" => BinaryPrimitives.ReadDoubleLittleEndian(b),
        "utf8" => Encoding.UTF8.GetString(b),
        _ => b,
    };

    private static byte[] Le(Action<byte[]> w) { var b = new byte[8]; w(b); return b; }
}

/// <summary>Language-neutral protocol + state schema. Copied by the runtime at spawn.</summary>
public sealed class Protocol : IDisposable
{
    internal readonly IntPtr Ptr;
    internal readonly Dictionary<string, string> ReceivesKinds = new(), SendsKinds = new();
    internal readonly Dictionary<string, uint> Fields = new();

    public Protocol()
    {
        Native.Init();
        AttoException.Check(Native.atto_protocol_create(out Ptr), "protocol_create");
    }

    public Protocol Receives(string type, string kind) { AttoException.Check(Native.atto_protocol_receives(Ptr, type, kind), type); ReceivesKinds[type] = kind; return this; }
    public Protocol Sends(string type, string kind) { AttoException.Check(Native.atto_protocol_sends(Ptr, type, kind), type); SendsKinds[type] = kind; return this; }
    public Protocol State(uint version) { AttoException.Check(Native.atto_protocol_state(Ptr, version), "state"); return this; }
    public Protocol Field(string name, string kind, uint offset) { AttoException.Check(Native.atto_protocol_field(Ptr, name, kind, offset), name); Fields[name] = offset; return this; }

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
        Protocol = rt.ProtocolOf(Self);
    }

    public object? Value => Codec.Decode(IsMigration ? "i64" : Protocol.ReceivesKinds[Type], Payload);

    public void Send(ulong to, string type, object? value = null)
    {
        var b = Codec.Encode(Protocol.SendsKinds.GetValueOrDefault(type), value);
        fixed (byte* p = b) AttoException.Check(Native.atto_turn_send(_s, _t, to, type, b.Length == 0 ? null : p, (uint)b.Length), "turn_send " + type);
    }

    public void Reply(string type, object? value = null) => Send(Sender, type, value);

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

    public Runtime(string substrate = "clr", ulong tenantBudget = 64UL << 20)
    {
        Native.Init();
        AttoException.Check(Native.atto_system_create(AbiMajor, substrate, tenantBudget, out Sys), "system_create");
    }

    public static uint AbiVersion { get { Native.Init(); return Native.atto_abi_version(); } }

    internal Protocol ProtocolOf(ulong id) => _actors[id].Protocol;

    public ulong Spawn(string name, Protocol p, Action<Turn> handler, ulong maxHeap = 64 << 10, uint mailbox = 0, string language = "csharp")
    {
        AttoException.Check(Native.atto_actor_spawn(Sys, name, language, p.Ptr, maxHeap, mailbox, out var id), "spawn " + name);
        _actors[id] = (handler, p);
        return id;
    }

    public void Upgrade(ulong actor, Protocol next, Action<Turn> handler)
    {
        AttoException.Check(Native.atto_actor_upgrade(Sys, actor, next.Ptr), "upgrade");
        _previous[actor] = _actors[actor];
        _actors[actor] = (handler, next);
    }

    public void Send(ulong to, string type, object? value = null) =>
        SendRaw(to, type, Codec.Encode(_actors.TryGetValue(to, out var a) ? a.Protocol.ReceivesKinds.GetValueOrDefault(type) : null, value));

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
    public void Dispose() { if (!_disposed) { _disposed = true; Native.atto_system_destroy(Sys); } }
}
