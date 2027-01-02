// Conformance scenario for the .NET binding (mirrors src/tests/test_core.c).
using Atto.Actors;

int passed = 0, failed = 0;
void Check(bool ok, string what) { if (ok) passed++; else { failed++; Console.Error.WriteLine("FAIL " + what); } }
void Expect(int status, Action a, string what)
{
    try { a(); Check(false, what + " (no exception)"); }
    catch (AttoException e) { Check(e.Status == status, $"{what} got {e.Status}"); }
}

Protocol CounterProto() => new Protocol().Receives("Inc", "i64").Receives("Get", "unit").Receives("Boom", "unit")
    .Sends("Value", "i64").State(1).Field("count", "i64", 0);

void Counter(Turn t)
{
    switch (t.Type)
    {
        case "Inc": t.SetI64("count", t.GetI64("count") + (long)t.Value!); break;
        case "Get": t.Reply("Value", t.GetI64("count")); break;
        case "Boom": t.Reply("Value", -1L); throw new InvalidOperationException("guest bug");
    }
}

long I64(Message? m) => (long)Codec.Decode("i64", m!.Value.Payload)!;

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    var b = rt.Spawn("b", CounterProto(), Counter);
    rt.Send(a, "Inc", 40L); rt.Send(a, "Inc", 2L); rt.Send(b, "Inc", 1000L);
    rt.Send(a, "Get"); rt.Send(b, "Get");
    Check(rt.Run() == 5, "five turns");
    var got = new Dictionary<ulong, long>();
    for (Message? m; (m = rt.Recv()) is not null;) got[m.Value.Sender] = I64(m);
    Check(got.Count == 2 && got[a] == 42 && got[b] == 1000, "round trip + isolation");
}

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    Expect(Status.Protocol, () => rt.SendRaw(a, "Nope", []), "undeclared type");
    Expect(Status.Payload, () => rt.SendRaw(a, "Inc", [1, 2]), "short i64");
    var f = rt.Spawn("f", new Protocol().Receives("Flag", "bool"), _ => { });
    Expect(Status.Payload, () => rt.SendRaw(f, "Flag", [2]), "bool must be 0/1");
}

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    var before = rt.Stats().Reserved;
    rt.Send(a, "Boom");
    rt.Run();
    Check(rt.State(a) == Status.Failed, "failed state");
    Check(rt.Recv() is null, "staged send discarded");
    Check(rt.Stats().Reserved == before - (64 << 10), "budget refunded");
    var c = rt.Controls();
    Check(c.Count == 1 && c[0] == new Control(a, Status.ControlFailed, Status.GuestFault), "control notice");
}

using (var rt = new Runtime("clr", 100_000))
{
    rt.Spawn("a", CounterProto(), Counter, 80_000);
    Expect(Status.Admission, () => rt.Spawn("b", CounterProto(), Counter, 80_000), "admission");
}

using (var rt = new Runtime())
{
    Ticket? ticket = null;
    var a = rt.Spawn("w", new Protocol().Receives("Start", "unit").Receives("Done", "i64").Sends("Value", "i64"), t =>
    {
        if (t.Type == "Start") ticket = t.Ticket();
        else t.Send(Status.Host, "Value", (long)t.Value! * 2);
    });
    rt.Send(a, "Start");
    rt.Run();
    await Task.Run(() => ticket!.Wake("Done", 21L));
    Expect(Status.Ticket, () => ticket!.Wake("Done", 1L), "ticket is one-shot");
    rt.Run();
    Check(I64(rt.Recv()) == 42, "woken from the thread pool");
}

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    rt.Send(a, "Inc", 5L);
    rt.Run();
    Protocol V2() => new Protocol().Receives("Get", "unit").Sends("Value", "f64").State(2).Field("count", "i64", 0).Field("avg", "f64", 8);
    rt.Upgrade(a, V2(), t => { t.SetI64("count", 999); throw new InvalidOperationException("migration bug"); });
    rt.Run();
    rt.Send(a, "Get");
    rt.Run();
    Check(I64(rt.Recv()) == 5, "rollback restored heap + handler");
    rt.Upgrade(a, V2(), t =>
    {
        if (t.IsMigration) t.SetF64("avg", t.GetI64("count") / 2.0);
        else t.Reply("Value", t.GetF64("avg"));
    });
    rt.Run();
    rt.Send(a, "Get");
    rt.Run();
    Check((double)Codec.Decode("f64", rt.Recv()!.Value.Payload)! == 2.5, "migrated state");
    Check(rt.Controls().Select(c => c.Kind).SequenceEqual([Status.ControlRolledBack, Status.ControlUpgraded]), "upgrade controls");
}

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    rt.Send(a, "Inc", 5L);
    rt.Send(a, "Get");
    rt.Send(a, "Inc", 2L);
    rt.Send(a, "Get");
    var v2 = new Protocol().Receives("Get", "unit").Sends("Value", "f64").State(2).Field("count", "i64", 0).Field("half", "f64", 8);
    rt.Upgrade(a, v2, t => // v2 cannot read Inc
    {
        if (t.IsMigration) t.SetF64("half", t.GetI64("count") / 2.0);
        else t.Reply("Value", t.GetF64("half"));
    });
    Expect(Status.Protocol, () => rt.Send(a, "Inc", 1L), "only the old protocol reads Inc");
    rt.Run();
    Check(I64(rt.Recv()) == 5, "mail before the last Inc ran on the old handler");
    Check((double)Codec.Decode("f64", rt.Recv()!.Value.Payload)! == 3.5, "mail behind it ran on the new handler");
    Check(rt.Controls().Select(c => c.Kind).SequenceEqual([Status.ControlUpgraded]), "no old mail was lost");
}

using (var rt = new Runtime())
{
    var a = rt.Spawn("a", CounterProto(), Counter);
    var v2 = new Protocol().Receives("Get", "unit").Sends("Value", "f64").State(2);
    var ran = new List<string>();
    rt.Send(a, "Inc", 5L);
    rt.Upgrade(a, v2, _ => ran.Add("given up"));
    rt.UpgradeLimit(a, 60000);
    Expect(Status.Protocol, () => rt.Send(a, "Inc", 1L), "the upgrade still waits");
    rt.UpgradeLimit(a, 0);
    Check(rt.Controls().Select(c => (c.Actor, c.Kind, c.Detail)).SequenceEqual([(a, Status.ControlRolledBack, Status.Timeout)]), "given up");
    Expect(Status.State, () => rt.UpgradeLimit(a, 0), "no upgrade waits");
    rt.Send(a, "Inc", 2L);
    rt.Send(a, "Get");
    rt.Run();
    Check(I64(rt.Recv()) == 7, "no mail was lost");
    rt.Upgrade(a, v2, _ => ran.Add("next"));
    rt.Run();
    Check(ran.SequenceEqual(["next"]), "only the next upgrade ran");
}

using (var rt = new Runtime())
{
    Protocol Proto(string kind, uint version) =>
        new Protocol().Receives("Get", "unit").Sends("Value", kind).Answers("Get", "Value").State(version);
    var a = rt.Spawn("a", Proto("i64", 1), t => t.Reply("Value", 5L));
    var asked = rt.Ask(a, "Get");
    rt.Upgrade(a, Proto("f64", 2), t => { if (!t.IsMigration) t.Reply("Value", 2.5); });
    Expect(Status.Protocol, () => rt.Ask(a, "Get"), "the answer of Get is changing");
    rt.Run();
    Check(asked.Poll()?.Value is 5L, "the old handler answered what it was asked");
    Check(rt.Call(a, "Get").Value is 2.5, "the new handler answers after the switch");
}

using (var rt = new Runtime())
{
    var j = rt.AbiJson(rt.Spawn("counter", CounterProto(), Counter, language: "fsharp"));
    Check(j.Contains("\"substrate\":\"clr\"") && j.Contains("\"guest_language\":\"fsharp\""), "actor description");
}

// ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----
using (var rt = new Runtime())
{
    var e = rt.Spawn("echo", new Protocol().Receives("Echo", "value").Receives("Ignore", "unit").Sends("Echoed", "value"),
        t => { if (t.Type == "Echo") t.Reply("Echoed", new Dictionary<string, object?> { ["echoed"] = t.Value }); });
    var msg = new Dictionary<string, object?>
    {
        ["z"] = new List<object?> { 1L, 2.5, "three", null, true },
        ["a"] = new ActorRef(e),
        ["nested"] = new Dictionary<string, object?> { ["k"] = new Dictionary<string, object?>() },
    };
    var r = rt.Call(e, "Echo", msg);
    Check(r.Type == "Echoed" && Values.Encode(r.Value).AsSpan().SequenceEqual(Values.Encode(new Dictionary<string, object?> { ["echoed"] = msg })), "echo round trip");
    var echoed = (Dictionary<string, object?>)((Dictionary<string, object?>)r.Value!)["echoed"]!;
    Check(echoed["a"] is ActorRef ar && ar.Id == e, "actor ref survives");
    Check(Values.Encode(new Dictionary<string, object?> { ["b"] = 1L, ["a"] = 2L }).AsSpan()
        .SequenceEqual(Values.Encode(new Dictionary<string, object?> { ["a"] = 2L, ["b"] = 1L })), "canonical");
    Expect(Status.NoReply, () => rt.Call(e, "Ignore"), "no reply");
    Expect(Status.Payload, () => rt.SendRaw(e, "Echo", [7, 2, 0, 0, 0]), "truncated map");
}

using (var rt = new Runtime())
{
    var p = new Protocol().Receives("Get", "unit").Sends("Value", "i64").Sends("Bye", "i64").Field("n", "i64", 0).OnStart("i64").OnStop();
    var a = rt.Spawn("life", p, t =>
    {
        if (t.IsStart) t.SetI64("n", (long)t.Value!);
        else if (t.IsStop) t.Send(Status.Host, "Bye", t.GetI64("n"));
        else t.Reply("Value", t.GetI64("n"));
    }, 4096, init: 7L);
    var r = rt.Call(a, "Get");
    Check(r.Type == "Value" && (long)r.Value! == 7, "start init");
    rt.Stop(a);
    rt.Run();
    var m = rt.Recv();
    Check(m is { } mm && mm.Sender == a && mm.Type == "Bye" && I64(m) == 7, "stop farewell");
    Check(rt.State(a) == Status.Stopped, "stopped");
}

// ---- compiled Atto actors next to C# actors, using the images `make images` builds ----
var root = Environment.GetEnvironmentVariable("ATTO_ROOT") ?? Path.GetFullPath("../..");
var images = Path.Combine(root, "build", "images");
using (var make = System.Diagnostics.Process.Start("make", ["-s", "-C", root, "images"])) { make.WaitForExit(); Check(make.ExitCode == 0, "make images"); }
var addsManifest = Path.Combine(images, "adds_field.manifest");
NativeImage Image(string name, byte[]? sha = null, string? manifest = null) =>
    new(Path.Combine(images, name + ".image"), "Counter", sha, manifest);
ulong Compiled(Runtime rt, string? reply = "Total") => rt.SpawnNative("counter", Image("v1"), "Add", reply);
long Add(Runtime rt, ulong id, long n) => (long)rt.Call(id, "Add", n).Value!;

using (var rt = new Runtime())
{
    ulong a = Compiled(rt), b = Compiled(rt);
    Check(rt.Call(a, "Add", 5L) == new Reply("Total", 5L), "native call");
    Check(Add(rt, b, 100) == 100, "native isolation");
    rt.Publish(a, Image("doubles"));
    Check(Add(rt, a, 5) == 15, "code swap keeps state");
    Expect(Status.State, () => rt.Publish(a, Image("renames")), "a rename is refused");
    rt.Publish(a, rt.LoadImage(Path.Combine(images, "adds_field.image"), "Counter", manifest: addsManifest));
    Check(Add(rt, a, 1) == 16006, "native migration");
    var abi = rt.AbiJson(a);
    Check(abi.Contains("\"total\"") && abi.Contains("\"seen\""), "real field names " + abi);
    Check(rt.Controls().Any(c => c.Kind == Status.ControlUpgraded), "upgraded notice");
}
using (var rt = new Runtime()) // an .attoabi file says whether the actor replies
{
    string Abi(string name) => Path.Combine(images, name + ".attoabi");
    var a = rt.SpawnNative("a", Image("adds_field", manifest: Abi("adds_field")));
    Check(rt.Call(a, "Message", 1L) == new Reply("Reply", 1006L), "reply from .attoabi");
    var silent = Image("v1", manifest: Abi("silent"));
    var b = rt.SpawnNative("b", silent);
    Expect(Status.NoReply, () => rt.Call(b, "Message", 1L), "a silent actor does not reply");
    Expect(Status.InvalidArg, () => rt.SpawnNative("c", silent, reply: "Total"), "a reply it cannot send");
    Expect(Status.AbiMismatch, () => Image("v1", manifest: Abi("adds_field")), "wrong .attoabi");
}
using (var rt = new Runtime())
{
    var native = Compiled(rt);
    var seen = new List<long>();
    var relay = rt.Spawn("relay", new Protocol().Receives("Go", "i64").Receives("Total", "i64").Sends("Add", "i64"), t =>
    {
        if (t.Type == "Go") t.Send(native, "Add", t.Value); else seen.Add((long)t.Value!);
    });
    rt.Send(relay, "Go", 20L);
    rt.Send(relay, "Go", 22L);
    rt.Run();
    Check(seen.SequenceEqual([20L, 42L]), "a C# actor talks to a compiled one");
    Expect(Status.NoSuchActor, () => rt.Publish(relay, Image("v1")), "publish to a C# actor");
    Expect(Status.State, () => rt.Upgrade(native, new Protocol().State(2), _ => { }), "upgrade a compiled actor");
}
using (var rt = new Runtime())
{
    ulong a = Compiled(rt), b = Compiled(rt), quiet = Compiled(rt, null);
    Expect(Status.GuestFault, () => Add(rt, a, -5), "native panic");
    Check(rt.State(a) == Status.Failed, "native failed state");
    Expect(Status.NoReply, () => rt.Call(quiet, "Add", 1L), "no reply type");
    Check(Add(rt, b, 13) == 13, "sibling still runs");
    rt.Publish(b, Image("converts")); // the fixture refuses to convert 13
    Check(Add(rt, b, 1) == 14 && rt.Controls().Any(c => c.Kind == Status.ControlRolledBack), "failed migration rolls back");
}
using (var rt = new Runtime())
{
    var digest = Convert.FromHexString(File.ReadAllText(Path.Combine(images, "v1.sha256")).Trim());
    ulong a;
    using (var image = Image("v1", digest)) a = rt.SpawnNative("counter", image, "Add", "Total");
    Check(Add(rt, a, 2) == 2, "a live actor keeps a disposed image");
    Expect(Status.InvalidArg, () => Image("doubles", digest), "wrong digest");
    Expect(Status.AbiMismatch, () => Image("unstubbed"), "no stub");
    Expect(Status.AbiMismatch, () => Image("v1", manifest: addsManifest), "wrong manifest");
    try { Image("missing"); Check(false, "missing file"); } catch (FileNotFoundException) { Check(true, "missing file"); }
}

Console.WriteLine($"dotnet: {passed} passed, {failed} failed");
return failed == 0 ? 0 : 1;
