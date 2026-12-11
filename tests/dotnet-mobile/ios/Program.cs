using Foundation;
using UIKit;

namespace FmdPackageSmoke;

internal static class Program
{
    private static void Main(string[] args)
    {
        UIApplication.Main(args, null, typeof(AppDelegate));
    }
}

[Register("FmdPackageSmokeApp")]
public sealed class AppDelegate : UIApplicationDelegate
{
    public override UISceneConfiguration GetConfiguration(UIApplication application, UISceneSession session,
        UISceneConnectionOptions options)
    {
        return new UISceneConfiguration("Package smoke", session.Role) { DelegateType = typeof(SceneDelegate) };
    }
}

[Register("FmdPackageSmokeScene")]
public sealed class SceneDelegate : UIWindowSceneDelegate
{
    private static int started;

    public override UIWindow? Window { get; set; }

    public override void WillConnect(UIScene scene, UISceneSession session, UISceneConnectionOptions connectionOptions)
    {
        if (scene is not UIWindowScene windowScene)
            return;

        var window = new UIWindow(windowScene) { RootViewController = new UIViewController() };
        Window = window;
        window.MakeKeyAndVisible();
        if (Interlocked.Exchange(ref started, 1) == 0)
        {
            string bundle = NSBundle.MainBundle.BundlePath;
            _ = Task.Run(() => VerifyPackage(bundle));
        }
    }

    private static void VerifyPackage(string bundle)
    {
        string documents = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
        Directory.CreateDirectory(documents);
        string resultPath = Path.Combine(documents, "result.txt");
        string result;
        try
        {
            NativeMux.Run(Path.Combine(bundle, "Frameworks"), Path.Combine(bundle, "input.ts"),
                Path.Combine(documents, "output.mkv"));
            result = "pass\n";
        }
        catch (Exception exception)
        {
            Console.Error.WriteLine(exception);
            result = $"fail\n{exception}\n";
        }

        string temporary = resultPath + ".tmp";
        File.WriteAllText(temporary, result);
        File.Move(temporary, resultPath, overwrite: true);
    }
}
