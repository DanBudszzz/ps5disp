package com.ps5disp.direct;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.NetworkInterface;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Self-contained one-click setup pipeline:
 *   1) Ensures the rooted tablet USB daemon (ps5disp_direct_daemon) is running on 127.0.0.1:47950
 *      (extracting the bundled asset, stopping any legacy Path A daemon, unlocking 120 Hz, and
 *      applying taskset/SCHED_FIFO).
 *   2) Ensures the PS5 sender (ps5_direct_disp.elf) is live by probing <ps5Ip>:9021 (with a fast
 *      parallel /24 subnet scan fallback), streaming the bundled ELF directly over Wi-Fi, and
 *      waiting for the USB-C HOST_INFO handshake.
 */
public final class OneClickSetup {
    private static final String TAG = "Ps5DispDirect";
    private static final String DAEMON_HOST = "127.0.0.1";
    private static final int DAEMON_PORT = 47950;
    private static final int PS5_ELF_PORT = 9021;
    private static final String ASSET_DAEMON = "ps5disp_direct_daemon";
    private static final String ASSET_ELF = "ps5_direct_disp.elf";
    private static final String REMOTE_DAEMON = "/data/local/tmp/ps5disp_direct_daemon";
    private static final String REMOTE_LOG = "/data/local/tmp/ps5disp_direct_daemon.log";
    private static final String REMOTE_PID = "/data/local/tmp/ps5disp_direct_daemon.pid";

    public interface Callback {
        void onProgress(String message);
        void onPs5IpFound(String ip);
        void onFinished(boolean readyForStream, String summary);
    }

    public interface BoolSupplier {
        boolean getAsBoolean();
    }

    private OneClickSetup() {}

    public static void runFullSetup(Context ctx, String preferredPs5Ip,
                                    BoolSupplier isHostReady, Callback cb) {
        final Context appCtx = ctx.getApplicationContext();
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> execute(appCtx, preferredPs5Ip, false, isHostReady, main, cb),
                "ps5disp-oneclick").start();
    }

    public static void sendElfOnly(Context ctx, String preferredPs5Ip,
                                   BoolSupplier isHostReady, Callback cb) {
        final Context appCtx = ctx.getApplicationContext();
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> execute(appCtx, preferredPs5Ip, true, isHostReady, main, cb),
                "ps5disp-sendelf").start();
    }

    private static void postProgress(Handler main, Callback cb, String msg) {
        Log.i(TAG, "[setup] " + msg);
        main.post(() -> cb.onProgress(msg));
    }

    private static void postIpFound(Handler main, Callback cb, String ip) {
        Log.i(TAG, "[setup] Discovered PS5 ELF loader at " + ip + ":" + PS5_ELF_PORT);
        main.post(() -> cb.onPs5IpFound(ip));
    }

    private static void postDone(Handler main, Callback cb, boolean ready, String msg) {
        Log.i(TAG, "[setup] done ready=" + ready + " msg=" + msg);
        main.post(() -> cb.onFinished(ready, msg));
    }

    private static void execute(Context ctx, String preferredPs5Ip, boolean elfOnly,
                                BoolSupplier isHostReady, Handler main, Callback cb) {
        try {
            if (!elfOnly) {
                String daemonErr = ensureDaemonRunning(ctx, main, cb);
                if (daemonErr != null) {
                    postDone(main, cb, false, daemonErr);
                    return;
                }
                if (isHostReady != null && isHostReady.getAsBoolean()) {
                    postDone(main, cb, true, "USB daemon & PS5 already connected.");
                    return;
                }
                // Give JNI bridge a brief moment to reconnect after a fresh daemon launch.
                if (waitForHostReady(isHostReady, 1200)) {
                    postDone(main, cb, true, "Connected to PS5 over USB-C.");
                    return;
                }
            } else {
                if (!probeTcp(DAEMON_HOST, DAEMON_PORT, 250)) {
                    postProgress(main, cb, "Note: tablet USB daemon is offline; sending ELF anyway...");
                }
            }

            String ip = preferredPs5Ip == null ? "" : preferredPs5Ip.trim();
            if (ip.isEmpty()) ip = "192.168.1.10";

            String targetIp = ip;
            postProgress(main, cb, "Probing PS5 ELF loader at " + ip + ":" + PS5_ELF_PORT + "...");
            if (!probeTcp(ip, PS5_ELF_PORT, 700)) {
                String scanned = scanLanForPs5(main, cb, ip);
                if (scanned == null) {
                    postDone(main, cb, false,
                            "PS5 ELF loader (:9021) not found on LAN. Boot jailbreak ELF loader or check PS5 IP.");
                    return;
                }
                targetIp = scanned;
                postIpFound(main, cb, targetIp);
            }

            postProgress(main, cb, "Sending " + ASSET_ELF + " to " + targetIp + ":" + PS5_ELF_PORT + "...");
            long sentBytes = streamAssetToTcp(ctx, ASSET_ELF, targetIp, PS5_ELF_PORT);
            Log.i(TAG, "[setup] Sent " + sentBytes + " bytes to " + targetIp + ":" + PS5_ELF_PORT);

            if (isHostReady == null) {
                postDone(main, cb, false,
                        "ELF sent (" + (sentBytes / 1024) + " KB) to " + targetIp + ":" + PS5_ELF_PORT + ".");
                return;
            }

            postProgress(main, cb, "ELF sent — waiting for USB-C handshake...");
            if (waitForHostReady(isHostReady, 5000)) {
                postDone(main, cb, true, "Connected to PS5 over USB-C.");
            } else {
                postDone(main, cb, false,
                        "ELF sent to " + targetIp + ":" + PS5_ELF_PORT + " — waiting for USB-C cable / handshake.");
            }
        } catch (Exception e) {
            Log.w(TAG, "[setup] failed", e);
            String msg = e.getMessage();
            postDone(main, cb, false, "Setup failed: " + (msg != null && !msg.isEmpty() ? msg : e.getClass().getSimpleName()));
        }
    }

    private static String ensureDaemonRunning(Context ctx, Handler main, Callback cb) {
        postProgress(main, cb, "Checking tablet USB daemon (127.0.0.1:" + DAEMON_PORT + ")...");
        if (probeTcp(DAEMON_HOST, DAEMON_PORT, 250)) {
            postProgress(main, cb, "Tablet USB daemon online.");
            return null;
        }

        File cached = new File(ctx.getCacheDir(), ASSET_DAEMON);
        try {
            postProgress(main, cb, "Extracting bundled USB daemon...");
            extractAsset(ctx, ASSET_DAEMON, cached);
        } catch (IOException e) {
            return "Could not extract bundled daemon: " + e.getMessage();
        }

        postProgress(main, cb, "Starting USB daemon with KernelSU root & unlocking 120 Hz...");
        String srcQuoted = shellQuote(cached.getAbsolutePath());
        String script =
                "for p in $(pidof tablet_usb_mux 2>/dev/null) $(pidof ps5disp_direct_daemon 2>/dev/null); do " +
                        "kill -INT \"$p\" 2>/dev/null || true; done; " +
                "sleep 1; " +
                "for p in $(pidof tablet_usb_mux 2>/dev/null) $(pidof ps5disp_direct_daemon 2>/dev/null); do " +
                        "kill -9 \"$p\" 2>/dev/null || true; done; " +
                "cp " + srcQuoted + " " + REMOTE_DAEMON + " && chmod 755 " + REMOTE_DAEMON + " || exit 2; " +
                "if command -v settings >/dev/null 2>&1; then " +
                        "settings put system peak_refresh_rate 120.0 >/dev/null 2>&1 || true; " +
                        "settings put system min_refresh_rate 120.0 >/dev/null 2>&1 || true; " +
                        "settings put system user_refresh_rate 120 >/dev/null 2>&1 || true; " +
                        "settings put system miui_refresh_rate 120 >/dev/null 2>&1 || true; " +
                        "settings put secure user_refresh_rate 120 >/dev/null 2>&1 || true; " +
                "fi; " +
                "rm -f " + REMOTE_LOG + " " + REMOTE_PID + "; " +
                "nohup " + REMOTE_DAEMON + " >" + REMOTE_LOG + " 2>&1 </dev/null & " +
                "echo $! >" + REMOTE_PID + "; " +
                "sleep 1; " +
                "for p in $(pidof ps5disp_direct_daemon 2>/dev/null); do " +
                        "command -v taskset >/dev/null 2>&1 && taskset -p f0 \"$p\" >/dev/null 2>&1 || true; " +
                        "if command -v chrt >/dev/null 2>&1 && chrt -f -p \"$p\" 50 >/dev/null 2>&1; then :; " +
                        "else command -v renice >/dev/null 2>&1 && renice -n -20 -p \"$p\" >/dev/null 2>&1 || true; fi; " +
                "done";

        Process proc = null;
        try {
            proc = new ProcessBuilder("su", "-c", script)
                    .redirectErrorStream(true)
                    .start();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            InputStream pis = proc.getInputStream();
            Thread reader = new Thread(() -> {
                byte[] buf = new byte[1024];
                try {
                    int n;
                    while ((n = pis.read(buf)) >= 0) {
                        if (out.size() < 4096) out.write(buf, 0, n);
                    }
                } catch (IOException ignored) {}
            }, "ps5disp-su-read");
            reader.setDaemon(true);
            reader.start();

            boolean finished = proc.waitFor(20, TimeUnit.SECONDS);
            if (!finished) {
                proc.destroyForcibly();
                return "Root request timed out. Grant root to PS5 Direct in KernelSU Manager, then try again.";
            }
            reader.join(500);
            int code = proc.exitValue();
            String suOut = out.toString(StandardCharsets.UTF_8.name()).trim();
            if (code != 0) {
                Log.w(TAG, "[setup] su exited " + code + " out=" + suOut);
                return "Grant root to PS5 Direct in KernelSU Manager, then tap again. (su rc=" + code + ")";
            }
        } catch (IOException e) {
            Log.w(TAG, "[setup] su launch failed", e);
            return "Root (su) unavailable — grant root to PS5 Direct in KernelSU Manager or start ps5disp_direct_daemon manually.";
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return "Setup interrupted.";
        } finally {
            if (proc != null) proc.destroy();
        }

        long deadline = System.currentTimeMillis() + 3500;
        while (System.currentTimeMillis() < deadline) {
            if (probeTcp(DAEMON_HOST, DAEMON_PORT, 250)) {
                postProgress(main, cb, "Tablet USB daemon started on 127.0.0.1:" + DAEMON_PORT + ".");
                return null;
            }
            sleepQuiet(200);
        }
        return "USB daemon did not open 127.0.0.1:" + DAEMON_PORT + ". Check " + REMOTE_LOG + " on the tablet.";
    }

    private static String scanLanForPs5(Handler main, Callback cb, String skipIp) {
        List<String> prefixes = new ArrayList<>();
        Set<String> ownIps = new LinkedHashSet<>();
        try {
            Enumeration<NetworkInterface> ifaces = NetworkInterface.getNetworkInterfaces();
            while (ifaces != null && ifaces.hasMoreElements()) {
                NetworkInterface nif = ifaces.nextElement();
                if (!nif.isUp() || nif.isLoopback() || nif.isPointToPoint()) continue;
                String name = nif.getName() == null ? "" : nif.getName().toLowerCase();
                if (name.startsWith("rmnet") || name.startsWith("ccmni") || name.startsWith("tun")
                        || name.startsWith("dummy")) {
                    continue;
                }
                for (InetAddress addr : Collections.list(nif.getInetAddresses())) {
                    if (!(addr instanceof Inet4Address)) continue;
                    if (addr.isLoopbackAddress() || addr.isLinkLocalAddress()) continue;
                    String ip = addr.getHostAddress();
                    if (ip == null) continue;
                    ownIps.add(ip);
                    int dot = ip.lastIndexOf('.');
                    if (dot > 0) {
                        String prefix = ip.substring(0, dot);
                        if (!prefixes.contains(prefix)) prefixes.add(prefix);
                    }
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "[setup] interface enum failed", e);
        }

        if (prefixes.isEmpty()) {
            Log.w(TAG, "[setup] no active LAN IPv4 interface to scan");
            return null;
        }

        for (String prefix : prefixes) {
            postProgress(main, cb, "PS5 not at " + skipIp + " — scanning " + prefix + ".0/24:" + PS5_ELF_PORT + "...");
            List<String> candidates = new ArrayList<>(254);
            for (int i = 1; i <= 254; ++i) {
                String candidate = prefix + "." + i;
                if (ownIps.contains(candidate) || candidate.equals(skipIp)) continue;
                candidates.add(candidate);
            }
            String found = parallelProbe(candidates, PS5_ELF_PORT, 450, 32);
            if (found != null) return found;
        }
        return null;
    }

    private static String parallelProbe(List<String> ips, int port, int timeoutMs, int threads) {
        ExecutorService pool = Executors.newFixedThreadPool(threads);
        AtomicReference<String> found = new AtomicReference<>(null);
        CountDownLatch latch = new CountDownLatch(ips.size());
        for (String ip : ips) {
            pool.execute(() -> {
                try {
                    if (found.get() == null && probeTcp(ip, port, timeoutMs)) {
                        found.compareAndSet(null, ip);
                    }
                } finally {
                    latch.countDown();
                }
            });
        }
        try {
            long waitDeadline = System.currentTimeMillis() + 6000;
            while (found.get() == null && System.currentTimeMillis() < waitDeadline) {
                if (latch.await(120, TimeUnit.MILLISECONDS)) break;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            pool.shutdownNow();
        }
        return found.get();
    }

    private static boolean waitForHostReady(BoolSupplier isHostReady, long timeoutMs) {
        if (isHostReady == null) return false;
        long deadline = System.currentTimeMillis() + timeoutMs;
        while (System.currentTimeMillis() < deadline) {
            if (isHostReady.getAsBoolean()) return true;
            sleepQuiet(250);
        }
        return isHostReady.getAsBoolean();
    }

    private static boolean probeTcp(String host, int port, int timeoutMs) {
        try (Socket s = new Socket()) {
            s.connect(new InetSocketAddress(host, port), timeoutMs);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static void extractAsset(Context ctx, String assetName, File dest) throws IOException {
        File parent = dest.getParentFile();
        if (parent != null && !parent.exists()) parent.mkdirs();
        File tmp = new File(dest.getAbsolutePath() + ".tmp");
        try (InputStream is = ctx.getAssets().open(assetName);
             FileOutputStream fos = new FileOutputStream(tmp)) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = is.read(buf)) >= 0) {
                fos.write(buf, 0, n);
            }
            fos.flush();
        }
        if (dest.exists() && !dest.delete()) {
            // Best-effort overwrite fallback
            Log.w(TAG, "[setup] could not delete existing " + dest);
        }
        if (!tmp.renameTo(dest)) {
            try (InputStream is = ctx.getAssets().open(assetName);
                 FileOutputStream fos = new FileOutputStream(dest)) {
                byte[] buf = new byte[16384];
                int n;
                while ((n = is.read(buf)) >= 0) {
                    fos.write(buf, 0, n);
                }
                fos.flush();
            }
            tmp.delete();
        }
        dest.setReadable(true, false);
    }

    private static long streamAssetToTcp(Context ctx, String assetName, String host, int port)
            throws IOException {
        long total = 0;
        try (Socket sock = new Socket()) {
            sock.setTcpNoDelay(true);
            sock.setSoTimeout(5000);
            sock.connect(new InetSocketAddress(host, port), 2000);
            try (InputStream is = ctx.getAssets().open(assetName)) {
                OutputStream os = sock.getOutputStream();
                byte[] buf = new byte[16384];
                int n;
                while ((n = is.read(buf)) >= 0) {
                    os.write(buf, 0, n);
                    total += n;
                }
                os.flush();
                try {
                    sock.shutdownOutput();
                } catch (IOException ignored) {}
            }
            sleepQuiet(400);
        }
        return total;
    }

    private static String shellQuote(String s) {
        return "'" + s.replace("'", "'\\''") + "'";
    }

    private static void sleepQuiet(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }
}
