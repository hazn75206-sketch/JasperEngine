package com.jaspergameengine.editor;

import android.Manifest;
import android.app.NativeActivity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.database.Cursor;
import android.graphics.Insets;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.provider.Settings;
import android.text.InputType;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import com.jaspergameengine.editor.mcp.McpServerService;

public class EditorActivity extends NativeActivity {
    private static final String TAG = "JasperEditor";
    private static final String STORAGE_PREFS = "jasper_storage";
    private static final String STORAGE_REQUESTED = "requested";
    private static final int STORAGE_PERMISSION_REQUEST = 1001;
    private static final String STARTUP_LOG_NAME = "editor-startup.log";
    private static final Object STARTUP_LOG_LOCK = new Object();
    private static Context startupLogContext;
    private static OutputStream startupLogStream;
    private static ParcelFileDescriptor startupLogDescriptor;
    private static boolean startupLogOpenAttempted;
    private static volatile String lastClipboardText = "";

    static {
        System.loadLibrary("jasperengine-editor-android");
    }

    private static native void nativeCommitText(String text);
    private static native void nativeDeleteBackward(int count);
    private static native void nativeKeyEvent(int keyCode, boolean down);
    private static native void nativeSetExternalLogDirectory(String directory);
    private static native void nativeSetDocumentsDirectory(String directory);
    private static native void nativeSetDisplayDensity(float density);
    private static native void nativeSetDisplayInsets(int left, int top, int right, int bottom);
    private static native void nativeStopMcp();

    public void startMcpService(final int port, final String url) {
        runOnUiThread(() -> McpServerService.start(this, port, url));
    }

    public void stopMcpService() {
        runOnUiThread(() -> McpServerService.stop(this));
    }

    public static void notifyMcpStop() {
        try {
            nativeStopMcp();
        } catch (Throwable t) {
            Log.w(TAG, "native MCP stop bridge unavailable", t);
        }
    }

    private View inputView;
    private String lastExternalLogDirectory = "";
    private String lastDocumentsDirectory = "";

    public static void logStartup(String message) {
        if (message == null) {
            return;
        }
        Log.i(TAG, message);
        String line = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(new Date()) + " " + message + "\n";
        synchronized (STARTUP_LOG_LOCK) {
            try {
                if (startupLogStream == null && !startupLogOpenAttempted && startupLogContext != null) {
                    startupLogOpenAttempted = true;
                    openStartupLogLocked();
                }
                if (startupLogStream != null) {
                    startupLogStream.write(line.getBytes(StandardCharsets.UTF_8));
                    startupLogStream.flush();
                }
            } catch (Throwable t) {
                Log.w(TAG, "startup log write failed", t);
            }
        }
    }

    private static void openStartupLogLocked() {
        Context context = startupLogContext;
        if (context == null) {
            return;
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            try {
                ContentResolver resolver = context.getContentResolver();
                String relativePath = Environment.DIRECTORY_DOWNLOADS + "/JasperEngine/";
                try (Cursor cursor = resolver.query(
                        MediaStore.Downloads.EXTERNAL_CONTENT_URI,
                        new String[]{MediaStore.MediaColumns._ID},
                        MediaStore.MediaColumns.RELATIVE_PATH + "=? AND " + MediaStore.MediaColumns.DISPLAY_NAME + "=?",
                        new String[]{relativePath, STARTUP_LOG_NAME},
                        null)) {
                    if (cursor != null) {
                        while (cursor.moveToNext()) {
                            long id = cursor.getLong(0);
                            resolver.delete(ContentUris.withAppendedId(MediaStore.Downloads.EXTERNAL_CONTENT_URI, id), null, null);
                        }
                    }
                } catch (Throwable ignored) {
                }
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.DISPLAY_NAME, STARTUP_LOG_NAME);
                values.put(MediaStore.MediaColumns.MIME_TYPE, "text/plain");
                values.put(MediaStore.MediaColumns.RELATIVE_PATH, relativePath);
                values.put(MediaStore.MediaColumns.IS_PENDING, 1);
                Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri != null) {
                    ParcelFileDescriptor descriptor = resolver.openFileDescriptor(uri, "w");
                    if (descriptor != null) {
                        startupLogDescriptor = descriptor;
                        startupLogStream = new FileOutputStream(descriptor.getFileDescriptor());
                        ContentValues published = new ContentValues();
                        published.put(MediaStore.MediaColumns.IS_PENDING, 0);
                        resolver.update(uri, published, null, null);
                        return;
                    }
                    resolver.delete(uri, null, null);
                }
            } catch (Throwable t) {
                Log.w(TAG, "MediaStore startup log unavailable", t);
            }
        }
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && Environment.isExternalStorageManager()) {
                File directory = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "JasperEngine");
                if (directory.exists() || directory.mkdirs()) {
                    startupLogStream = new FileOutputStream(new File(directory, STARTUP_LOG_NAME), false);
                    return;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Download startup log unavailable", t);
        }
        try {
            startupLogStream = new FileOutputStream(new File(context.getFilesDir(), STARTUP_LOG_NAME), false);
        } catch (Throwable t) {
            Log.w(TAG, "Internal startup log unavailable", t);
        }
    }

    private static void closeStartupLog() {
        synchronized (STARTUP_LOG_LOCK) {
            try {
                if (startupLogStream != null) {
                    startupLogStream.close();
                }
            } catch (Throwable ignored) {
            }
            try {
                if (startupLogDescriptor != null) {
                    startupLogDescriptor.close();
                }
            } catch (Throwable ignored) {
            }
            startupLogStream = null;
            startupLogDescriptor = null;
        }
    }

    private void updateDisplayDensity() {
        if (getResources() == null || getResources().getDisplayMetrics() == null) {
            return;
        }
        nativeSetDisplayDensity(getResources().getDisplayMetrics().density);
    }

    private void updateDisplayInsets(WindowInsets insets) {
        if (insets == null) {
            return;
        }
        int left = 0, top = 0, right = 0, bottom = 0;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Insets cutout = insets.getInsets(WindowInsets.Type.displayCutout());
            left = cutout.left;
            top = cutout.top;
            right = cutout.right;
            bottom = cutout.bottom;
        } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            android.view.DisplayCutout displayCutout = insets.getDisplayCutout();
            if (displayCutout != null) {
                left = displayCutout.getSafeInsetLeft();
                top = displayCutout.getSafeInsetTop();
                right = displayCutout.getSafeInsetRight();
                bottom = displayCutout.getSafeInsetBottom();
            }
        }
        nativeSetDisplayInsets(left, top, right, bottom);
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveFullscreen() {
        Window window = getWindow();
        if (window == null) {
            return;
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                controller.hide(WindowInsets.Type.systemBars());
            }
        } else {
            window.getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
    }

    private void installDisplayInsetsListener() {
        View decor = getWindow().getDecorView();
        WindowInsets initial = decor.getRootWindowInsets();
        if (initial != null) {
            updateDisplayInsets(initial);
        }
        decor.setOnApplyWindowInsetsListener((view, insets) -> {
            updateDisplayInsets(insets);
            return insets;
        });
        decor.requestApplyInsets();
    }

    private void installUncaughtExceptionHandler() {
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, throwable) -> {
            logStartup("Java uncaught exception in " + thread.getName() + ": " + Log.getStackTraceString(throwable));
            if (previous != null) {
                previous.uncaughtException(thread, throwable);
            } else {
                android.os.Process.killProcess(android.os.Process.myPid());
                System.exit(10);
            }
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        if (startupLogContext == null) {
            try {
                startupLogContext = getApplicationContext();
            } catch (Throwable ignored) {
            }
            if (startupLogContext == null) {
                startupLogContext = this;
            }
        }
        installUncaughtExceptionHandler();
        updateDisplayDensity();
        logStartup("EditorActivity.onCreate before super");
        super.onCreate(savedInstanceState);
        logStartup("EditorActivity.onCreate after super");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            WindowManager.LayoutParams attrs = getWindow().getAttributes();
            attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(attrs);
        }
        applyImmersiveFullscreen();
        installDisplayInsetsListener();

        inputView = new View(this) {
            @Override
            public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
                return createInputConnection(outAttrs);
            }
        };
        inputView.setFocusable(true);
        inputView.setFocusableInTouchMode(true);
        inputView.setAlpha(0.0f);
        addContentView(inputView, new ViewGroup.LayoutParams(1, 1));

        ensureStorageAccess();
    }

    @Override
    protected void onStart() {
        logStartup("EditorActivity.onStart");
        super.onStart();
    }

    @Override
    protected void onResume() {
        super.onResume();
        logStartup("EditorActivity.onResume");
        updateDisplayDensity();
        applyImmersiveFullscreen();
        getWindow().getDecorView().requestApplyInsets();
        notifyStorageAccess();
    }

    @Override
    protected void onPause() {
        logStartup("EditorActivity.onPause");
        super.onPause();
    }

    @Override
    protected void onStop() {
        logStartup("EditorActivity.onStop");
        super.onStop();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveFullscreen();
            getWindow().getDecorView().requestApplyInsets();
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        logStartup("EditorActivity.onConfigurationChanged");
        updateDisplayDensity();
        applyImmersiveFullscreen();
        getWindow().getDecorView().requestApplyInsets();
    }

    @Override
    protected void onDestroy() {
        logStartup("EditorActivity.onDestroy");
        super.onDestroy();
        closeStartupLog();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == STORAGE_PERMISSION_REQUEST) {
            notifyStorageAccess();
        }
    }

    public boolean hasAllFilesAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    @SuppressWarnings("deprecation")
    public String getExternalLogDirectory() {
        if (!hasAllFilesAccess()) {
            return "";
        }
        File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
        if (downloads == null) {
            return "";
        }
        File directory = new File(downloads, "JasperEngine");
        if (!directory.exists() && !directory.mkdirs()) {
            Log.w(TAG, "Could not create external log directory: " + directory);
            return "";
        }
        return directory.getAbsolutePath();
    }

    @SuppressWarnings("deprecation")
    public String getDocumentsDirectory() {
        if (!hasAllFilesAccess()) {
            return "";
        }
        File documents = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS);
        if (documents == null) {
            return "";
        }
        if (!documents.exists() && !documents.mkdirs()) {
            Log.w(TAG, "Could not create Documents directory: " + documents);
            return "";
        }
        return documents.getAbsolutePath();
    }

    private void ensureStorageAccess() {
        if (hasAllFilesAccess()) {
            return;
        }
        SharedPreferences preferences = getSharedPreferences(STORAGE_PREFS, MODE_PRIVATE);
        if (preferences.getBoolean(STORAGE_REQUESTED, false)) {
            return;
        }
        preferences.edit().putBoolean(STORAGE_REQUESTED, true).apply();

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                intent.setData(Uri.parse("package:" + getPackageName()));
                startActivity(intent);
            } catch (Exception e) {
                Log.w(TAG, "Could not open app all-files settings", e);
                try {
                    startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Exception ignored) {
                    Log.w(TAG, "Could not open all-files settings");
                }
            }
        } else if (checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.WRITE_EXTERNAL_STORAGE}, STORAGE_PERMISSION_REQUEST);
        }
    }

    private void notifyStorageAccess() {
        if (!hasAllFilesAccess()) {
            logStartup("All-files access not granted");
            return;
        }
        String directory = getExternalLogDirectory();
        if (!directory.isEmpty() && !directory.equals(lastExternalLogDirectory)) {
            try {
                nativeSetExternalLogDirectory(directory);
                lastExternalLogDirectory = directory;
                logStartup("External log directory: " + directory);
            } catch (Throwable t) {
                logStartup("Native external log directory bridge unavailable: " + t);
            }
        }
        String documentsDirectory = getDocumentsDirectory();
        if (!documentsDirectory.isEmpty() && !documentsDirectory.equals(lastDocumentsDirectory)) {
            try {
                nativeSetDocumentsDirectory(documentsDirectory);
                lastDocumentsDirectory = documentsDirectory;
                logStartup("Documents directory: " + documentsDirectory);
            } catch (Throwable t) {
                logStartup("Native documents directory bridge unavailable: " + t);
            }
        }
    }

    public void setClipboardText(final String text) {
        final String value = text == null ? "" : text;
        lastClipboardText = value;
        runOnUiThread(() -> {
            try {
                ClipboardManager manager = (ClipboardManager)getSystemService(Context.CLIPBOARD_SERVICE);
                if (manager != null) {
                    manager.setPrimaryClip(ClipData.newPlainText("JasperEngine", value));
                }
            } catch (Throwable t) {
                Log.w(TAG, "Could not set system clipboard", t);
            }
        });
    }

    private String readClipboardText() {
        try {
            ClipboardManager manager = (ClipboardManager)getSystemService(Context.CLIPBOARD_SERVICE);
            if (manager != null && manager.hasPrimaryClip()) {
                ClipData clip = manager.getPrimaryClip();
                if (clip != null && clip.getItemCount() > 0) {
                    CharSequence text = clip.getItemAt(0).coerceToText(this);
                    if (text != null) {
                        lastClipboardText = text.toString();
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Could not read system clipboard", t);
        }
        return lastClipboardText;
    }

    public String getClipboardText() {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            return readClipboardText();
        }
        final String[] result = {lastClipboardText};
        final CountDownLatch latch = new CountDownLatch(1);
        runOnUiThread(() -> {
            result[0] = readClipboardText();
            latch.countDown();
        });
        try {
            latch.await(300, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        return result[0] == null ? "" : result[0];
    }

    public String saveTextFileToDownloads(String fileName, String content) {
        String safeName = (fileName == null || fileName.trim().isEmpty()) ? "console.log" : fileName.trim();
        safeName = safeName.replace('/', '_').replace('\\', '_');
        if (safeName.isEmpty()) {
            safeName = "console.log";
        }
        final byte[] bytes = (content == null ? "" : content).getBytes(StandardCharsets.UTF_8);
        final String relativePath = Environment.DIRECTORY_DOWNLOADS + "/JasperEngine/";

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            Uri uri = null;
            try {
                ContentResolver resolver = getContentResolver();
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.DISPLAY_NAME, safeName);
                values.put(MediaStore.MediaColumns.MIME_TYPE, "text/plain");
                values.put(MediaStore.MediaColumns.RELATIVE_PATH, relativePath);
                values.put(MediaStore.MediaColumns.IS_PENDING, 1);
                uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri != null) {
                    try (OutputStream stream = resolver.openOutputStream(uri, "w")) {
                        if (stream != null) {
                            stream.write(bytes);
                            stream.flush();
                        } else {
                            throw new IllegalStateException("Downloads output stream unavailable");
                        }
                    }
                    ContentValues published = new ContentValues();
                    published.put(MediaStore.MediaColumns.IS_PENDING, 0);
                    resolver.update(uri, published, null, null);
                    return "Downloads/JasperEngine/" + safeName;
                }
            } catch (Throwable t) {
                Log.w(TAG, "MediaStore log export failed", t);
                if (uri != null) {
                    try {
                        getContentResolver().delete(uri, null, null);
                    } catch (Throwable ignored) {
                    }
                }
            }
        }

        try {
            if (hasAllFilesAccess()) {
                File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
                if (downloads != null) {
                    File directory = new File(downloads, "JasperEngine");
                    if (directory.exists() || directory.mkdirs()) {
                        File file = new File(directory, safeName);
                        try (FileOutputStream out = new FileOutputStream(file)) {
                            out.write(bytes);
                        }
                        return file.getAbsolutePath();
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Download log export failed", t);
        }

        try {
            File base = getExternalFilesDir(null);
            if (base == null) {
                base = getFilesDir();
            }
            File directory = new File(base, "JasperEngine");
            if (directory.exists() || directory.mkdirs()) {
                File file = new File(directory, safeName);
                try (FileOutputStream out = new FileOutputStream(file)) {
                    out.write(bytes);
                }
                return file.getAbsolutePath();
            }
        } catch (Throwable t) {
            Log.w(TAG, "App log export failed", t);
        }
        return "";
    }

    public void showSoftKeyboard() {
        runOnUiThread(() -> {
            if (inputView == null) {
                return;
            }
            inputView.requestFocus();
            InputMethodManager imm = (InputMethodManager)getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null) {
                imm.showSoftInput(inputView, InputMethodManager.SHOW_IMPLICIT);
            }
        });
    }

    public void hideSoftKeyboard() {
        runOnUiThread(() -> {
            InputMethodManager imm = (InputMethodManager)getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm != null && inputView != null) {
                imm.hideSoftInputFromWindow(inputView.getWindowToken(), 0);
            }
        });
    }

    private InputConnection createInputConnection(EditorInfo outAttrs) {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
        outAttrs.imeOptions = EditorInfo.IME_ACTION_DONE | EditorInfo.IME_FLAG_NO_FULLSCREEN;
        return new BaseInputConnection(inputView, false) {
            @Override
            public boolean commitText(CharSequence text, int newCursorPosition) {
                if (text != null) nativeCommitText(text.toString());
                return true;
            }

            @Override
            public boolean deleteSurroundingText(int beforeLength, int afterLength) {
                if (beforeLength > 0) nativeDeleteBackward(beforeLength);
                return true;
            }

            @Override
            public boolean sendKeyEvent(KeyEvent event) {
                if (event != null) {
                    int code = event.getKeyCode();
                    if (code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_DEL || code == KeyEvent.KEYCODE_FORWARD_DEL) {
                        nativeKeyEvent(code, event.getAction() == KeyEvent.ACTION_DOWN);
                        return true;
                    }
                }
                return super.sendKeyEvent(event);
            }
        };
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            return true;
        }
        return super.onKeyUp(keyCode, event);
    }
}
