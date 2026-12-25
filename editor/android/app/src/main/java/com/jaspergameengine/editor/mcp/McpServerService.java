package com.jaspergameengine.editor.mcp;

import android.Manifest;
import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;
import android.util.Log;
import android.widget.Toast;
import com.jaspergameengine.editor.EditorActivity;

public class McpServerService extends Service {
    private static final String TAG = "JasperMcp";
    private static final String CHANNEL_ID = "jasper_mcp";
    private static final int NOTIF_ID = 47615;
    private static final String EXTRA_PORT = "port";
    private static final String EXTRA_URL = "url";
    private static final long WAKE_LOCK_MS = 6 * 60 * 60 * 1000L;

    public static final String ACTION_STOP_MCP = "com.jaspergameengine.editor.mcp.STOP";
    public static final String ACTION_COPY_URL_MCP = "com.jaspergameengine.editor.mcp.COPY_URL";

    private static volatile String currentUrl = "";
    private static volatile int currentPort = 47615;
    private static McpServerService instance;

    private PowerManager.WakeLock wakeLock;

    public static void start(Context context, int port, String url) {
        if (context == null) return;
        currentPort = port;
        currentUrl = url == null ? "" : url;
        requestNotificationPermission(context);
        try {
            Intent intent = new Intent(context, McpServerService.class);
            intent.putExtra(EXTRA_PORT, port);
            intent.putExtra(EXTRA_URL, currentUrl);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                context.startForegroundService(intent);
            } else {
                context.startService(intent);
            }
        } catch (Exception e) {
            Log.w(TAG, "start foreground service failed", e);
        }
    }

    public static void stop(Context context) {
        if (context == null) return;
        McpServerService service = instance;
        if (service != null) {
            try {
                service.stopSelf();
            } catch (Exception ignored) {
            }
            instance = null;
        } else {
            try {
                context.stopService(new Intent(context, McpServerService.class));
            } catch (Exception ignored) {
            }
        }
        try {
            NotificationManager manager = (NotificationManager) context.getSystemService(Context.NOTIFICATION_SERVICE);
            if (manager != null) manager.cancel(NOTIF_ID);
        } catch (Exception ignored) {
        }
    }

    private static void requestNotificationPermission(Context context) {
        if (Build.VERSION.SDK_INT < 33 || !(context instanceof Activity)) return;
        Activity activity = (Activity) context;
        if (activity.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            try {
                activity.requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, NOTIF_ID);
            } catch (Exception e) {
                Log.w(TAG, "notification permission request failed", e);
            }
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        instance = this;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        int port = intent != null ? intent.getIntExtra(EXTRA_PORT, currentPort) : currentPort;
        String url = intent != null ? intent.getStringExtra(EXTRA_URL) : currentUrl;
        if (url == null || url.isEmpty()) {
            url = "http://127.0.0.1:" + port + "/mcp";
        }
        currentPort = port;
        currentUrl = url;
        createChannel();
        Notification notification = buildNotification(port, url);
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                startForeground(NOTIF_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(NOTIF_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_NONE);
            } else {
                startForeground(NOTIF_ID, notification);
            }
        } catch (Exception e) {
            Log.w(TAG, "startForeground failed", e);
            try {
                startForeground(NOTIF_ID, notification);
            } catch (Exception ignored) {
            }
        }
        acquireWakeLock();
        return START_NOT_STICKY;
    }

    private void acquireWakeLock() {
        try {
            PowerManager manager = (PowerManager) getSystemService(Context.POWER_SERVICE);
            if (manager != null && manager.isWakeLockLevelSupported(PowerManager.PARTIAL_WAKE_LOCK)) {
                if (wakeLock == null) {
                    wakeLock = manager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "jasper:mcp");
                    wakeLock.setReferenceCounted(false);
                }
                wakeLock.acquire(WAKE_LOCK_MS);
            }
        } catch (Exception e) {
            Log.w(TAG, "wake lock failed", e);
        }
    }

    private void releaseWakeLock() {
        try {
            if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        } catch (Exception ignored) {
        }
        wakeLock = null;
    }

    @Override
    public void onDestroy() {
        releaseWakeLock();
        instance = null;
        try {
            NotificationManager manager = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (manager != null) manager.cancel(NOTIF_ID);
        } catch (Exception ignored) {
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void createChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return;
        NotificationManager manager = getSystemService(NotificationManager.class);
        if (manager == null) return;
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID, "MCP Server", NotificationManager.IMPORTANCE_LOW);
        channel.setDescription("JasperEngine MCP HTTP server status");
        channel.setShowBadge(false);
        manager.createNotificationChannel(channel);
    }

    private Notification buildNotification(int port, String url) {
        Intent copyIntent = new Intent(this, CopyUrlReceiver.class);
        copyIntent.setAction(ACTION_COPY_URL_MCP);
        PendingIntent copyPi = PendingIntent.getBroadcast(this, 1, copyIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Intent stopIntent = new Intent(this, StopReceiver.class);
        stopIntent.setAction(ACTION_STOP_MCP);
        PendingIntent stopPi = PendingIntent.getBroadcast(this, 2, stopIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        PendingIntent openPi = null;
        Intent launch = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (launch != null) {
            launch.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            openPi = PendingIntent.getActivity(this, 3, launch,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        }

        Notification.Builder builder = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        builder.setSmallIcon(android.R.drawable.ic_menu_compass)
                .setContentTitle("MCP server running")
                .setContentText(url)
                .setStyle(new Notification.BigTextStyle().bigText(url))
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setShowWhen(false)
                .setCategory(Notification.CATEGORY_SERVICE)
                .addAction(new Notification.Action.Builder(
                        android.graphics.drawable.Icon.createWithResource(this, android.R.drawable.ic_menu_compass),
                        "Copy URL", copyPi).build())
                .addAction(new Notification.Action.Builder(
                        android.graphics.drawable.Icon.createWithResource(this, android.R.drawable.ic_menu_close_clear_cancel),
                        "Stop server", stopPi).build());
        if (openPi != null) builder.setContentIntent(openPi);
        return builder.build();
    }

    private static void copyUrl(Context context) {
        String url = currentUrl;
        if (url == null || url.isEmpty()) url = "http://127.0.0.1:" + currentPort + "/mcp";
        try {
            ClipboardManager manager = (ClipboardManager) context.getSystemService(Context.CLIPBOARD_SERVICE);
            if (manager != null) manager.setPrimaryClip(ClipData.newPlainText("MCP URL", url));
            Toast.makeText(context, "MCP URL copied", Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Log.w(TAG, "copy URL failed", e);
        }
    }

    public static class CopyUrlReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent != null && ACTION_COPY_URL_MCP.equals(intent.getAction())) copyUrl(context);
        }
    }

    public static class StopReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent == null || !ACTION_STOP_MCP.equals(intent.getAction())) return;
            Log.i(TAG, "stopping MCP server from notification");
            McpServerService.stop(context);
            EditorActivity.notifyMcpStop();
        }
    }
}
