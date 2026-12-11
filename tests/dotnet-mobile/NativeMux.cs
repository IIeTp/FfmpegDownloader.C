using System;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace FmdPackageSmoke;

// Test-only projections of the published 0.3.0 C structs on 64-bit targets.
// The omitted bytes stay zero. check_layout.c verifies the offsets against the NuGet headers.
internal static unsafe partial class NativeMux
{
#if IOS
    private const string Library = "__Internal";
#else
    private const string Library = "ffmpeg_downloader";
#endif

    private const int InvalidArgument = 1;
    private const int SystemError = 9;
    private const int RuntimeError = 13;

    [StructLayout(LayoutKind.Explicit, Size = 280)]
    private struct Error
    {
        [FieldOffset(0)] public int Code;
        [FieldOffset(4)] public int Cause;
        [FieldOffset(24)] public fixed byte Message[256];
    }

    [StructLayout(LayoutKind.Explicit, Size = 104)]
    private struct Request
    {
        [FieldOffset(0)] public byte* Url;
        [FieldOffset(24)] public byte HasRange;
        [FieldOffset(80)] public nuint InputIndex;
        [FieldOffset(88)] public nuint SegmentIndex;
    }

    [StructLayout(LayoutKind.Explicit, Size = 40)]
    private struct Receiver
    {
        [FieldOffset(0)] public nint Context;
        [FieldOffset(16)] public delegate* unmanaged[Cdecl]<nint, byte*, nuint, int> Write;
    }

    [StructLayout(LayoutKind.Explicit, Size = 16)]
    private struct Transport
    {
        [FieldOffset(0)] public nint Context;
        [FieldOffset(8)] public delegate* unmanaged[Cdecl]<nint, Request*, Receiver*, Error*, int> Fetch;
    }

    [StructLayout(LayoutKind.Explicit, Size = 176)]
    private struct Segment
    {
        [FieldOffset(0)] public Request Request;
    }

    [StructLayout(LayoutKind.Explicit, Size = 120)]
    private struct Input
    {
        [FieldOffset(0)] public Segment* Segments;
        [FieldOffset(8)] public nuint Count;
        [FieldOffset(16)] public int Format;
    }

    [StructLayout(LayoutKind.Explicit, Size = 160)]
    private struct Track
    {
        [FieldOffset(8)] public int Type;
        [FieldOffset(24)] public byte* Title;
        [FieldOffset(32)] public byte* Language;
    }

    [StructLayout(LayoutKind.Explicit, Size = 48)]
    private struct Chapter
    {
        [FieldOffset(8)] public long EndUs;
        [FieldOffset(16)] public byte* Title;
    }

    [StructLayout(LayoutKind.Explicit, Size = 368)]
    private struct Plan
    {
        [FieldOffset(0)] public byte* OutputPath;
        [FieldOffset(8)] public Input* Inputs;
        [FieldOffset(16)] public nuint InputCount;
        [FieldOffset(24)] public Track* Tracks;
        [FieldOffset(32)] public nuint TrackCount;
        [FieldOffset(48)] public Transport* Transport;
        [FieldOffset(56)] public nuint Parallelism;
        [FieldOffset(184)] public Chapter* Chapters;
        [FieldOffset(192)] public nuint ChapterCount;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Result
    {
        public byte* OutputPath;
    }

    private sealed class Fixture(byte[] payload)
    {
        public readonly byte[] Payload = payload;
        public int Requests;
        public Exception? TransportError;
    }

    [LibraryImport(Library, EntryPoint = "fmd_load_ffmpeg", StringMarshalling = StringMarshalling.Utf8)]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial int LoadFfmpeg(string path, Error* error);

    [LibraryImport(Library, EntryPoint = "fmd_validate_plan")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial int Validate(Plan* plan, Error* error);

    [LibraryImport(Library, EntryPoint = "fmd_run")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial int RunNative(Plan* plan, Result* result, Error* error);

    [LibraryImport(Library, EntryPoint = "fmd_result_release")]
    [UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])]
    private static partial void Release(Result* result);

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    [SuppressMessage("Design", "CA1031", Justification = "Exceptions must not cross the C callback boundary.")]
    private static int Fetch(nint context, Request* request, Receiver* receiver, Error* error)
    {
        Fixture? fixture = null;
        try
        {
            fixture = (Fixture)GCHandle.FromIntPtr(context).Target!;
            if (Interlocked.Increment(ref fixture.Requests) != 1 || request->InputIndex != 0 ||
                request->SegmentIndex != 0 || request->HasRange != 0 ||
                Marshal.PtrToStringUTF8((nint)request->Url) != "http://fixture/runtime.ts")
            {
                return InvalidArgument;
            }

            fixed (byte* bytes = fixture.Payload)
            {
                return receiver->Write(receiver->Context, bytes, (nuint)fixture.Payload.Length);
            }
        }
        catch (Exception exception)
        {
            if (fixture is not null)
                fixture.TransportError = exception;
            return SystemError;
        }
    }

    public static void Run(string runtimeDirectory, string inputPath, string outputPath)
    {
        if (IntPtr.Size != 8)
            throw new PlatformNotSupportedException("This smoke test checks the 64-bit package ABI.");

        var fixture = new Fixture(File.ReadAllBytes(inputPath));
        if (fixture.Payload.Length == 0 || File.Exists(outputPath))
            throw new InvalidOperationException("The smoke needs a nonempty input and a fresh output path.");

        var handle = GCHandle.Alloc(fixture);
        Result result = default;
        try
        {
            fixed (byte* output = Encoding.UTF8.GetBytes(outputPath + '\0'))
            fixed (byte* url = "http://fixture/runtime.ts\0"u8, audioTitle = "Runtime audio\0"u8,
                         videoTitle = "Runtime video\0"u8, language = "eng\0"u8,
                         chapterTitle = "Runtime chapter\0"u8)
            {
                var transport = new Transport { Context = GCHandle.ToIntPtr(handle), Fetch = &Fetch };
                var segment = new Segment { Request = new Request { Url = url } };
                var input = new Input { Segments = &segment, Count = 1, Format = 1 }; // FMD_INPUT_MPEGTS
                Track* tracks = stackalloc Track[2];
                tracks[0] = new Track { Type = 1, Title = audioTitle, Language = language }; // FMD_AUDIO
                tracks[1] = new Track { Type = 0, Title = videoTitle }; // FMD_VIDEO
                var chapter = new Chapter { EndUs = 400000, Title = chapterTitle };
                var plan = new Plan
                {
                    OutputPath = output,
                    Inputs = &input,
                    InputCount = 1,
                    Tracks = tracks,
                    TrackCount = 2,
                    Transport = &transport,
                    Parallelism = 1,
                    Chapters = &chapter,
                    ChapterCount = 1
                };
                Error error = default;
                Expect("run before loading FFmpeg", RunNative(&plan, &result, &error), RuntimeError, &error);
                if (Volatile.Read(ref fixture.Requests) != 0 || result.OutputPath != null || File.Exists(outputPath))
                    throw new InvalidOperationException("The call before runtime selection started the mux.");

                Expect("load app-supplied FFmpeg", LoadFfmpeg(runtimeDirectory, &error), 0, &error);
                Expect("validate the C plan", Validate(&plan, &error), 0, &error);
                int status = RunNative(&plan, &result, &error);
                if (fixture.TransportError is { } transportError)
                    throw new InvalidOperationException("The managed transport callback failed.", transportError);
                Expect("mux the fixture to MKV", status, 0, &error);
                if (Volatile.Read(ref fixture.Requests) != 1 || Marshal.PtrToStringUTF8((nint)result.OutputPath) != outputPath ||
                    !File.Exists(outputPath) || new FileInfo(outputPath).Length == 0)
                    throw new InvalidOperationException("Mux did not publish the requested MKV after one managed fetch.");
            }
        }
        finally
        {
            handle.Free();
            if (result.OutputPath != null)
                Release(&result);
        }
    }

    private static void Expect(string operation, int actual, int expected, Error* error)
    {
        if (actual != expected || (actual != 0 && error->Code != actual))
        {
            string? detail = Marshal.PtrToStringUTF8((nint)error->Message);
            throw new InvalidOperationException(
                $"Could not {operation}. Status {actual}, native error {error->Code}/{error->Cause}, expected {expected}. {detail}");
        }
    }
}
