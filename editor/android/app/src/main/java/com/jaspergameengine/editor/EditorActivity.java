package com.jaspergameengine.editor;

import android.Manifest;
import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.text.InputType;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import java.io.File;

public class EditorActivity extends NativeActivity {
    private static final String TAG = "JasperEditor";
    private static final String STORAGE_PREFS = "jasper_storage";
    private static final String STORAGE_REQUESTED = "requested";
    private static final int STORAGE_PERMISSION_REQUEST = 1001;

    private static native void nativeCommitText(String text);
    private static native void nativeDeleteBackward(int count);
    private static native void nativeKeyEvent(int keyCode, boolean down);
    private static native void nativeSetExternalLogDirectory(String directory);

    private View inputView;
    private String lastExternalLogDirectory = "";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "EditorActivity.onCreate");
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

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
    protected void onResume() {
        super.onResume();
        notifyStorageAccess();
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
            return;
        }
        String directory = getExternalLogDirectory();
        if (directory.isEmpty() || directory.equals(lastExternalLogDirectory)) {
            return;
        }
        try {
            nativeSetExternalLogDirectory(directory);
            lastExternalLogDirectory = directory;
            Log.i(TAG, "External log directory: " + directory);
        } catch (Throwable t) {
            Log.w(TAG, "Native external log directory bridge unavailable", t);
        }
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
