import android.content.Context;
import android.content.Intent;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.FileObserver;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.view.KeyEvent;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * OneOS host MediaSession proxy for Bluetooth AVRCP media buttons.
 *
 * Holds active media-button focus on HyperOS while Guest Mode audio is alive and
 * forwards play/pause/next/previous/headsethook events to the guest injector
 * socket. PlaybackState tracks the guest oneos-audio-sink audio.active marker so
 * AVRCP sees real PLAYING/PAUSED state while the session stays active. Runs via
 * app_process64 as root; stops cleanly on SIGTERM (binder death also releases
 * the session).
 */
public final class OneosMediaSession {
    private static String sSock = "/data/adb/oneos-mi/run/ipc/media.sock";
    private static String sActivePath = "/data/adb/oneos-mi/run/ipc/audio.active";
    private static MediaSession sSession;
    private static Context sCtx;
    private static PowerManager.WakeLock sResumeWakeLock;
    private static long sLastCmdMs = 0;
    private static String sLastCmd = "";
    private static volatile boolean sStopped = false;
    private static volatile boolean sPlaying = false;

    private static boolean readAudioActive() {
        File f = new File(sActivePath);
        try (FileInputStream in = new FileInputStream(f)) {
            int b = in.read();
            return b == '1';
        } catch (Throwable t) {
            return false;
        }
    }

    private static PlaybackState buildState(boolean playing) {
        long actions = PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE |
                PlaybackState.ACTION_PLAY_PAUSE | PlaybackState.ACTION_SKIP_TO_NEXT |
                PlaybackState.ACTION_SKIP_TO_PREVIOUS | PlaybackState.ACTION_STOP;
        return new PlaybackState.Builder()
                .setActions(actions)
                .setState(playing ? PlaybackState.STATE_PLAYING : PlaybackState.STATE_PAUSED,
                        PlaybackState.PLAYBACK_POSITION_UNKNOWN,
                        playing ? 1.0f : 0.0f,
                        SystemClock.elapsedRealtime())
                .build();
    }

    private static void publishState(boolean playing, String reason) {
        sPlaying = playing;
        if (sSession != null) {
            try {
                sSession.setPlaybackState(buildState(playing));
            } catch (Throwable t) {
                System.err.println("MEDIA_SESSION_STATE_ERR=" + t);
                System.err.flush();
            }
        }
        System.out.println("MEDIA_SESSION_STATE state=" + (playing ? "PLAYING" : "PAUSED") +
                " active=1 reason=" + reason);
        System.out.flush();
    }

    private static void markAudioActive(boolean active, String reason) {
        if (sPlaying == active) return;
        publishState(active, reason);
    }

    private static String cmdForKeyCode(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_MEDIA_PLAY: return "play";
            case KeyEvent.KEYCODE_MEDIA_PAUSE: return "pause";
            case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE: return "play-pause";
            case KeyEvent.KEYCODE_MEDIA_NEXT: return "next";
            case KeyEvent.KEYCODE_MEDIA_PREVIOUS: return "previous";
            case KeyEvent.KEYCODE_MEDIA_STOP: return "stop";
            case KeyEvent.KEYCODE_HEADSETHOOK: return "headsethook";
            default: return null;
        }
    }

    private static String normalizeCommand(String cmd) {
        boolean active = readAudioActive();
        markAudioActive(active, "cmd_pre_check");
        if ("pause".equals(cmd) && !active) {
            System.out.println("MEDIA_SESSION_TRANSLATE in=pause out=play-pause active=0");
            System.out.flush();
            return "play-pause";
        }
        if ("play".equals(cmd) && active) {
            System.out.println("MEDIA_SESSION_TRANSLATE in=play out=play-pause active=1");
            System.out.flush();
            return "play-pause";
        }
        return cmd;
    }

    private static void holdResumeWakeLock(String cmd, String src) {
        if (!("play".equals(cmd) || "play-pause".equals(cmd))) return;
        try {
            if (sCtx == null) return;
            PowerManager pm = (PowerManager) sCtx.getSystemService(Context.POWER_SERVICE);
            if (pm == null || pm.isInteractive()) return;
            if (sResumeWakeLock == null) {
                sResumeWakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK,
                        "OneOS:MediaResume");
                sResumeWakeLock.setReferenceCounted(false);
            }
            sResumeWakeLock.acquire(3000L);
            System.out.println("MEDIA_SESSION_WAKELOCK acq=1 ms=3000 cmd=" + cmd + " src=" + src);
            System.out.flush();
        } catch (Throwable t) {
            System.err.println("MEDIA_SESSION_WAKELOCK_ERR=" + t);
            System.err.flush();
        }
    }

    private static void unfreezeGuestCgroup() {
        File f = new File("/sys/fs/cgroup/oneos_guest/cgroup.freeze");
        if (!f.exists() || !f.canWrite()) return;
        try (FileOutputStream fos = new FileOutputStream(f)) {
            fos.write(new byte[]{'0', '\n'});
            fos.flush();
        } catch (Throwable ignored) {
        }
    }

    private static synchronized void sendCommand(String rawCmd, String src) {
        unfreezeGuestCgroup();
        String cmd = normalizeCommand(rawCmd);
        long now = SystemClock.uptimeMillis();
        if (cmd.equals(sLastCmd) && now - sLastCmdMs < 150) return;
        sLastCmd = cmd;
        sLastCmdMs = now;
        System.out.println("MEDIA_SESSION_CMD cmd=" + cmd + " raw=" + rawCmd + " src=" + src);
        System.out.flush();
        holdResumeWakeLock(cmd, src);
        try {
            LocalSocket s = new LocalSocket();
            s.connect(new LocalSocketAddress(sSock, LocalSocketAddress.Namespace.FILESYSTEM));
            OutputStream os = s.getOutputStream();
            os.write((cmd + "\n").getBytes(StandardCharsets.US_ASCII));
            os.flush();
            s.close();
        } catch (Throwable t) {
            System.err.println("MEDIA_SESSION_SEND_ERR cmd=" + cmd + " err=" + t);
            System.err.flush();
        }
    }

    private static Context createContext() throws Exception {
        Looper.prepareMainLooper();
        Class<?> atCls = Class.forName("android.app.ActivityThread");
        Object at = atCls.getMethod("systemMain").invoke(null);
        Context ctx = (Context) atCls.getMethod("getSystemContext").invoke(at);
        try {
            Class<?> mfpi = Class.forName("android.media.MediaFrameworkPlatformInitializer");
            Class<?> msm = Class.forName("android.media.MediaServiceManager");
            Object mgr = msm.getConstructor().newInstance();
            mfpi.getMethod("setMediaServiceManager", msm).invoke(null, mgr);
        } catch (Throwable t) {
            System.err.println("MEDIA_SESSION_INIT_WARN=" + t);
        }
        return ctx;
    }

    public static void main(String[] args) {
        String activeArg = null;
        for (int i = 0; i < args.length - 1; i++) {
            if ("--sock".equals(args[i])) sSock = args[i + 1];
            else if ("--active-file".equals(args[i])) activeArg = args[i + 1];
        }
        if (activeArg != null && !activeArg.isEmpty()) {
            sActivePath = activeArg;
        } else {
            int slash = sSock.lastIndexOf('/');
            if (slash > 0) sActivePath = sSock.substring(0, slash + 1) + "audio.active";
        }
        System.out.println("MEDIA_SESSION_PROXY_START sock=" + sSock + " active=" + sActivePath);
        System.out.flush();
        try {
            final Context ctx = createContext();
            sCtx = ctx;
            final MediaSession session = new MediaSession(ctx, "OneOS-Media");
            sSession = session;
            session.setFlags(MediaSession.FLAG_HANDLES_MEDIA_BUTTONS | 2);
            final MediaSession.Callback callback = new MediaSession.Callback() {
                @Override
                public boolean onMediaButtonEvent(Intent intent) {
                    if (intent == null) return false;
                    Object extra = intent.getParcelableExtra(Intent.EXTRA_KEY_EVENT);
                    if (!(extra instanceof KeyEvent)) return false;
                    KeyEvent ev = (KeyEvent) extra;
                    if (ev.getAction() != KeyEvent.ACTION_DOWN || ev.getRepeatCount() != 0)
                        return true;
                    String cmd = cmdForKeyCode(ev.getKeyCode());
                    if (cmd != null) sendCommand(cmd, "media_button");
                    return true;
                }

                @Override public void onPlay() { sendCommand("play", "callback"); }
                @Override public void onPause() { sendCommand("pause", "callback"); }
                @Override public void onSkipToNext() { sendCommand("next", "callback"); }
                @Override public void onSkipToPrevious() { sendCommand("previous", "callback"); }
                @Override public void onStop() { sendCommand("stop", "callback"); }
            };
            session.setCallback(callback);
            boolean initialActive = readAudioActive();
            session.setActive(true);
            publishState(initialActive, "startup");
            Runtime.getRuntime().addShutdownHook(new Thread(new Runnable() {
                @Override public void run() {
                    sStopped = true;
                    try {
                        if (sResumeWakeLock != null && sResumeWakeLock.isHeld())
                            sResumeWakeLock.release();
                        session.setActive(false);
                        session.release();
                    } catch (Throwable ignored) {
                    }
                    System.out.println("MEDIA_SESSION_PROXY_STOP");
                    System.out.flush();
                }
            }));
            System.out.println("MEDIA_SESSION_PROXY_READY active=" + (session.isActive() ? 1 : 0) +
                    " state=" + (sPlaying ? "PLAYING" : "PAUSED"));
            System.out.flush();
            final File activeFile = new File(sActivePath);
            final File activeDir = activeFile.getParentFile();
            final String activeName = activeFile.getName();
            final Object pollLock = new Object();
            FileObserver observer = null;
            if (activeDir != null) {
                observer = new FileObserver(activeDir.getAbsolutePath(),
                        FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE) {
                    @Override
                    public void onEvent(int event, String path) {
                        if (activeName.equals(path)) {
                            synchronized (pollLock) {
                                pollLock.notifyAll();
                            }
                        }
                    }
                };
                try {
                    observer.startWatching();
                } catch (Throwable ignored) {
                    observer = null;
                }
            }
            final FileObserver activeObserver = observer;
            Thread poller = new Thread(new Runnable() {
                @Override public void run() {
                    while (!sStopped) {
                        try {
                            synchronized (pollLock) {
                                pollLock.wait(5000L);
                            }
                            if (sStopped) break;
                            boolean active = readAudioActive();
                            markAudioActive(active, "audio_marker");
                            if (!session.isActive()) session.setActive(true);
                        } catch (Throwable ignored) {
                        }
                    }
                    if (activeObserver != null) {
                        try { activeObserver.stopWatching(); } catch (Throwable ignored) {}
                    }
                }
            }, "OneosMediaPoll");
            poller.setDaemon(true);
            poller.start();
            Looper.loop();
        } catch (Throwable t) {
            System.err.println("MEDIA_SESSION_PROXY_ERR=" + t);
            t.printStackTrace(System.err);
            System.err.flush();
            System.exit(1);
        }
    }
}
