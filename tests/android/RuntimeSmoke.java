package org.ffmpegdownloader.smoke;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.Context;
import android.os.Bundle;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

public final class RuntimeSmoke extends Instrumentation {
    private static native String nativeAbi();
    private static native boolean runNative(String runtime, String input, String output);

    @Override public void onCreate(Bundle arguments) {
        super.onCreate(arguments);
        start();
    }

    @Override public void onStart() {
        Bundle report = new Bundle();
        try {
            System.loadLibrary("fmd_smoke");
            Context application = getTargetContext();
            File input = new File(application.getFilesDir(), "runtime.ts");
            File output = new File(application.getFilesDir(), "runtime.mkv");
            if (output.exists() && !output.delete()) {
                throw new IllegalStateException("Could not remove previous test output");
            }
            try (InputStream source = application.getAssets().open("runtime.ts");
                 FileOutputStream file = new FileOutputStream(input)) {
                byte[] buffer = new byte[8192];
                for (int count; (count = source.read(buffer)) != -1;) {
                    file.write(buffer, 0, count);
                }
            }
            report.putString("nativeAbi", nativeAbi());
            if (!runNative(application.getApplicationInfo().nativeLibraryDir,
                           input.getAbsolutePath(), output.getAbsolutePath())) {
                throw new IllegalStateException("Android native runtime contract failed");
            }
            report.putString("fmdResult", "passed");
            finish(Activity.RESULT_OK, report);
        } catch (Throwable failure) {
            report.putString("fmdResult", "failed");
            report.putString("stream", Log.getStackTraceString(failure));
            finish(Activity.RESULT_CANCELED, report);
        }
    }
}
