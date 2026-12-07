// SPDX-License-Identifier: BSD-2-Clause
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace Fluxion.Net;

/// <summary>Why there is no answer (fx_net_error); Ok for an answer, whatever its status.</summary>
public enum NetError { Ok, BadUrl, NotSecure, Dns, Connect, Tls, Timeout, Cancelled, TooLarge, Broken, CannotSave, OutOfMemory }

public readonly record struct Header(string Name, string Value);

/// <summary>What to ask: copied when it is sent.</summary>
public sealed class Request(string url)
{
    public string Method { get; init; } = "GET";
    public string Url { get; init; } = url;
    public IReadOnlyList<Header> Headers { get; init; } = [];
    public ReadOnlyMemory<byte> Body { get; init; }
    /// <summary>application/octet-stream for a body without one.</summary>
    public string? ContentType { get; init; }
    /// <summary>0 for as long as it takes.</summary>
    public uint TimeoutMs { get; init; } = 30_000;
    public uint Redirects { get; init; } = 5;
    public ulong MaxBody { get; init; } = 64ul << 20;
    /// <summary>The file a success's body goes into instead of memory, whole or not at all.</summary>
    public string? SaveTo { get; init; }
}

public readonly record struct Progress(bool Started, ulong Received, ulong? Total);

/// <summary>A request that has ended. Its body is the native one's, valid until Dispose.</summary>
public sealed unsafe class Done : IDisposable
{
    private Native.Done native;

    internal Done(in Native.Done d)
    {
        native = d;
        Id = d.Id;
        Error = (NetError)d.Error;
        Reason = Marshal.PtrToStringUTF8((nint)d.Reason) ?? "";
        Status = (int)d.Response.Status;
        Size = d.Response.Size;
        var headers = new Header[d.Response.HeaderCount];
        for (int i = 0; i < headers.Length; i++)
            headers[i] = new(Marshal.PtrToStringUTF8((nint)d.Response.Headers[i].Name)!, Marshal.PtrToStringUTF8((nint)d.Response.Headers[i].Value)!);
        Headers = headers;
    }

    public uint Id { get; }
    public NetError Error { get; }
    public string Reason { get; }
    public int Status { get; }
    public IReadOnlyList<Header> Headers { get; }
    /// <summary>How many bytes the body had, after any compression was undone.</summary>
    public ulong Size { get; }
    /// <summary>Empty when the body went to a file.</summary>
    public ReadOnlySpan<byte> Body => native.Storage == null ? default : new(native.Response.Body, checked((int)native.Response.BodyLen));
    public string BodyText => Encoding.UTF8.GetString(Body);

    /// <summary>The value of the first header of the name, whatever its case.</summary>
    public string? Header(string name)
    {
        foreach (var h in Headers) if (string.Equals(h.Name, name, StringComparison.OrdinalIgnoreCase)) return h.Value;
        return null;
    }

    public void Dispose()
    {
        fixed (Native.Done* d = &native) Native.fx_net_done_free(d);
        GC.SuppressFinalize(this);
    }

    ~Done() { fixed (Native.Done* d = &native) Native.fx_net_done_free(d); }
}

/// <summary>Web requests for a game: each on a worker thread of the client's, a few
/// at a time, and their answers collected once a frame with Update.</summary>
public sealed unsafe class Client : IDisposable
{
    private nint handle;

    public Client(uint maxRunning = 4, bool allowPlainHttp = false, string userAgent = "fluxion-net")
    {
        var ua = Encoding.UTF8.GetBytes(userAgent + "\0");
        fixed (byte* u = ua)
        {
            var o = new Native.Options { MaxRunning = maxRunning, AllowPlainHttp = allowPlainHttp ? 1u : 0u, UserAgent = u };
            handle = Native.fx_net_create(&o);
        }
        if (handle == 0) throw new OutOfMemoryException("fx_net_create");
    }

    public static uint AbiVersion => Native.fx_net_abi_version();
    public static string ErrorName(NetError e) => Marshal.PtrToStringUTF8((nint)Native.fx_net_error_name((int)e)) ?? "";

    /// <summary>Asks; its id. It starts at once if fewer than maxRunning are on their way.</summary>
    public uint Send(Request r)
    {
        // Every string as UTF-8 in one block: the core copies them before this returns.
        var strings = new List<string?> { r.Method, r.Url, r.ContentType, r.SaveTo };
        foreach (var h in r.Headers) { strings.Add(h.Name); strings.Add(h.Value); }
        int size = 0;
        foreach (var s in strings) size += s is null ? 0 : Encoding.UTF8.GetByteCount(s) + 1;
        byte* block = (byte*)NativeMemory.Alloc((nuint)Math.Max(size, 1));
        var headers = (Native.Header*)NativeMemory.Alloc((nuint)(Math.Max(r.Headers.Count, 1) * sizeof(Native.Header)));
        try
        {
            byte* p = block;
            byte* Put(string? s)
            {
                if (s is null) return null;
                byte* at = p;
                int n = Encoding.UTF8.GetBytes(s, new Span<byte>(p, size - (int)(p - block)));
                p[n] = 0;
                p += n + 1;
                return at;
            }
            var req = new Native.Request
            {
                Method = Put(r.Method), Url = Put(r.Url), ContentType = Put(r.ContentType), SaveTo = Put(r.SaveTo),
                Headers = headers, HeaderCount = (nuint)r.Headers.Count,
                TimeoutMs = r.TimeoutMs, Redirects = r.Redirects, MaxBody = r.MaxBody,
            };
            for (int i = 0; i < r.Headers.Count; i++) headers[i] = new Native.Header { Name = Put(r.Headers[i].Name), Value = Put(r.Headers[i].Value) };
            fixed (byte* body = r.Body.Span)
            {
                req.Body = body;
                req.BodyLen = (nuint)r.Body.Length;
                uint id = Native.fx_net_send(handle, &req);
                return id != 0 ? id : throw new OutOfMemoryException("fx_net_send");
            }
        }
        finally
        {
            NativeMemory.Free(headers);
            NativeMemory.Free(block);
        }
    }

    public void Cancel(uint id) => Native.fx_net_cancel(handle, id);

    /// <summary>How far one not yet collected has come; null when there is none.</summary>
    public Progress? GetProgress(uint id)
    {
        Native.Progress p;
        if (Native.fx_net_get_progress(handle, id, &p) == 0) return null;
        return new Progress(p.Started != 0, p.Received, p.HasTotal != 0 ? p.Total : null);
    }

    /// <summary>How many are not yet collected: waiting, on their way, or done.</summary>
    public int Pending => (int)Native.fx_net_pending(handle);

    /// <summary>Ends what has run past its time, gives what has ended (each the caller's
    /// to dispose) and starts what waits. Once a frame.</summary>
    public IReadOnlyList<Done> Update(int max = 16)
    {
        if (Native.fx_net_pending(handle) == 0) return [];
        var into = stackalloc Native.Done[max];
        int n = (int)Native.fx_net_update(handle, into, (nuint)max);
        if (n == 0) return [];
        var done = new Done[n];
        for (int i = 0; i < n; i++) done[i] = new Done(into[i]);
        return done;
    }

    public void Dispose()
    {
        if (handle != 0) Native.fx_net_destroy(handle);
        handle = 0;
        GC.SuppressFinalize(this);
    }

    ~Client() { if (handle != 0) Native.fx_net_destroy(handle); }
}

internal static unsafe partial class Native
{
    private const string Lib = "fluxion_net";

    [StructLayout(LayoutKind.Sequential)] public struct Header { public byte* Name, Value; }
    [StructLayout(LayoutKind.Sequential)] public struct Options { public uint MaxRunning, AllowPlainHttp; public byte* UserAgent; }
    [StructLayout(LayoutKind.Sequential)]
    public struct Request
    {
        public byte* Method, Url;
        public Header* Headers;
        public nuint HeaderCount;
        public byte* Body;
        public nuint BodyLen;
        public byte* ContentType;
        public uint TimeoutMs, Redirects;
        public ulong MaxBody;
        public byte* SaveTo;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct Response
    {
        public uint Status, HeaderCount;
        public Header* Headers;
        public byte* Body;
        public ulong BodyLen, Size;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct Done
    {
        public uint Id;
        public int Error;
        public byte* Reason;
        public Response Response;
        public void* Storage;
    }
    [StructLayout(LayoutKind.Sequential)] public struct Progress { public uint Started, HasTotal; public ulong Received, Total; }

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial uint fx_net_abi_version();
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial byte* fx_net_error_name(int error);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial nint fx_net_create(Options* options);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial void fx_net_destroy(nint client);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial uint fx_net_send(nint client, Request* request);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial void fx_net_cancel(nint client, uint id);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial int fx_net_get_progress(nint client, uint id, Progress* progress);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial nuint fx_net_pending(nint client);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial nuint fx_net_update(nint client, Done* into, nuint capacity);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] public static partial void fx_net_done_free(Done* done);
}
