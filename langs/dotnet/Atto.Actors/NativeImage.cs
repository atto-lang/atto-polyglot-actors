using System.Runtime.InteropServices;

namespace Atto.Actors;

/// <summary>
/// One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
/// native_image_stub.c. Any number of actors and runtimes can use it, also after it is
/// disposed. Not available on Windows. Native code is trusted: a crash in it ends this process.
/// </summary>
public sealed unsafe class NativeImage : IDisposable
{
    private IntPtr _ptr;

    /// <param name="sha256">32 bytes. Any other file is refused before its code runs. Take it from a trusted release record.</param>
    /// <param name="manifest">A file the compiler wrote next to the image. Either kind gives the real field names. An .attoabi also says whether the actor replies.</param>
    public NativeImage(string path, string actorType, byte[]? sha256 = null, string? manifest = null)
    {
        if (sha256 is { Length: not 32 }) throw new ArgumentException("sha256 must be 32 bytes", nameof(sha256));
        File.OpenRead(path).Dispose(); // a missing file is .NET's error to throw
        var text = manifest is null ? null : File.ReadAllBytes(manifest);
        Native.Init();
        fixed (byte* d = sha256) AttoException.Check(Native.atto_native_image_load(path, d, actorType, out _ptr), "LoadImage " + path);
        if (text is null) return;
        int st;
        fixed (byte* t = text) st = Native.atto_native_image_describe(_ptr, t, (uint)text.Length);
        if (st == Status.Ok) return;
        Dispose();
        AttoException.Check(st, $"manifest {manifest} does not describe {path}");
    }

    internal IntPtr Ptr => _ptr != IntPtr.Zero ? _ptr : throw new ObjectDisposedException(nameof(NativeImage));

    private void Release()
    {
        var p = Interlocked.Exchange(ref _ptr, IntPtr.Zero);
        if (p != IntPtr.Zero) Native.atto_native_image_release(p);
    }

    public void Dispose() { Release(); GC.SuppressFinalize(this); }
    ~NativeImage() => Release();
}
