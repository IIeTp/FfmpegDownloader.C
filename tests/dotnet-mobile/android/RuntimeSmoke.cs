using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Android.App;
using Android.OS;
using Android.Runtime;

namespace FmdPackageSmoke;

[Instrumentation(Name = "org.ffmpegdownloader.packagesmoke.RuntimeSmoke",
                 TargetPackage = "org.ffmpegdownloader.packagesmoke")]
public sealed class RuntimeSmoke(IntPtr handle, JniHandleOwnership transfer) : Instrumentation(handle, transfer)
{
    public override void OnCreate(Bundle? arguments)
    {
        base.OnCreate(arguments);
        Start();
    }

    public override void OnStart()
    {
        using var report = new Bundle();
        try
        {
            var application = TargetContext ?? throw new InvalidOperationException("The test app context is missing.");
            var directory = application.ApplicationInfo?.NativeLibraryDir
                ?? throw new InvalidOperationException("The app did not extract its native libraries.");
            var files = application.FilesDir?.AbsolutePath
                ?? throw new InvalidOperationException("The app did not receive a writable files directory.");
            string input = Path.Combine(files, "runtime.ts");
            string output = Path.Combine(files, "runtime.mkv");
            using (var source = application.Assets!.Open("runtime.ts"))
            using (var destination = File.Create(input))
            {
                source.CopyTo(destination);
            }

            File.Delete(output);
            using (var library = File.OpenRead(Path.Combine(directory, "libffmpeg_downloader.so")))
            {
                report.PutString("downloaderSha256", Convert.ToHexString(SHA256.HashData(library)).ToLowerInvariant());
            }
            report.PutString("managedArchitecture", RuntimeInformation.ProcessArchitecture.ToString());
            NativeMux.Run(directory, input, output);
            report.PutString("fmdResult", "passed");
            Finish(Result.Ok, report);
        }
        catch (Exception failure)
        {
            report.PutString("fmdResult", "failed");
            report.PutString("stream", failure.ToString());
            Finish(Result.Canceled, report);
        }
    }
}
