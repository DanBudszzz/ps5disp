package com.ps5disp.direct;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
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
 *      without kicking out an already-connected JNI viewer socket.
 *   2) Connects to the PS5 ELF loader (:9021) using DTIM-tolerant timeouts (~1000 ms Wi-Fi
 *      power-save wakeups): tries the preferred IP first, then scans /proc/net/arp neighbors and
 *      every host across all active LAN IPv4 /24 subnets in parallel. Reuses the winning Socket
 *      directly to stream assets/ps5_direct_disp.elf.
 */
public final class OneClickSetup {
    private static final String TAG = "Ps5DispDirect";
    private static final String DAEMON_HOST = "127.0.0.1";
    private static final int DAEMON_PORT = 47950;
    private static final int PS5_ELF_PORT = 9021;
    private static final int DIRECT_CONNECT_TIMEOUT_MS = 2500;
    private static final int SCAN_CONNECT_TIMEOUT_MS = 1800;
    private static final int SCAN_THREADS = 85;
    private static final long SCAN_DEADLINE_MS = 10000L;
    private static final int HOST_READY_WAIT_MS = 6000;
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

    private static final class FoundSocket {
        final String ip;
        final Socket socket;
        FoundSocket(String ip, Socket socket) {
            this.ip = ip;
            this.socket = socket;
        }
    }

    private static final class LocalNet {
        final List<String> prefixes = new ArrayList<>();
        final Set<String> ownIps = new LinkedHashSet<>();
    }

    private OneClickSetup() {}

    public static void runFullSetup(Context ctx, String preferredPs5Ip,
                                    BoolSupplier isDaemonConnected,
                                    BoolSupplier isHostReady, Callback cb) {
        final Context appCtx = ctx.getApplicationContext();
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> execute(appCtx, preferredPs5Ip, false, isDaemonConnected, isHostReady, main, cb),
                "ps5disp-oneclick").start();
    }

    public static void sendElfOnly(Context ctx, String preferredPs5Ip,
                                   BoolSupplier isDaemonConnected,
                                   BoolSupplier isHostReady, Callback cb) {
        final Context appCtx = ctx.getApplicationContext();
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> execute(appCtx, preferredPs5Ip, true, isDaemonConnected, isHostReady, main, cb),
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
                                BoolSupplier isDaemonConnected, BoolSupplier isHostReady,
                                Handler main, Callback cb) {
        FoundSocket target = null;
        try {
            if (!elfOnly) {
                String daemonErr = ensureDaemonRunning(ctx, isDaemonConnected, main, cb);
                if (daemonErr != null) {
                    postDone(main, cb, false, daemonErr);
                    return;
                }
                if (isHostReady != null && isHostReady.getAsBoolean()) {
                    postDone(main, cb, true, "USB daemon & PS5 already connected.");
                    return;
                }
                if (waitForHostReady(isHostReady, 1200)) {
                    postDone(main, cb, true, "Connected to PS5 over USB-C.");
                    return;
                }
            } else {
                boolean daemonUp = (isDaemonConnected != null && isDaemonConnected.getAsBoolean())
                        || probeTcp(DAEMON_HOST, DAEMON_PORT, 250);
                if (!daemonUp) {
                    postProgress(main, cb, "Note: tablet USB daemon is offline; sending ELF anyway...");
                }
            }

            LocalNet localNet = collectLocalNets();
            String ip = preferredPs5Ip == null ? "" : preferredPs5Ip.trim();
            boolean skipDirect = ip.isEmpty() || ip.startsWith("127.") || localNet.ownIps.contains(ip);
            String triedIp = null;

            if (!skipDirect) {
                triedIp = ip;
                postProgress(main, cb, "Connecting to PS5 ELF loader at " + ip + ":" + PS5_ELF_PORT + "...");
                Socket direct = connectTcp(ip, PS5_ELF_PORT, DIRECT_CONNECT_TIMEOUT_MS);
                if (direct != null) {
                    target = new FoundSocket(ip, direct);
                }
            } else {
                postProgress(main, cb, "Scanning all LAN IPs for PS5 ELF loader (:" + PS5_ELF_PORT + ")...");
            }

            if (target == null) {
                target = scanLanForPs5(main, cb, localNet, triedIp);
                if (target == null) {
                    postDone(main, cb, false,
                            "PS5 ELF loader (:" + PS5_ELF_PORT + ") not found on LAN. Boot jailbreak ELF loader or check PS5 IP.");
                    return;
                }
                if (!target.ip.equals(ip)) {
                    postIpFound(main, cb, target.ip);
                }
            }

            postProgress(main, cb, "Sending " + ASSET_ELF + " to " + target.ip + ":" + PS5_ELF_PORT + "...");
            String sentIp = target.ip;
            Socket elfSock = target.socket;
            target = null;
            long sentBytes = streamAssetToSocket(ctx, ASSET_ELF, elfSock);
            Log.i(TAG, "[setup] Sent " + sentBytes + " bytes to " + sentIp + ":" + PS5_ELF_PORT);

            if (isHostReady == null) {
                drainPs5Output(elfSock, null, 2000);
                closeQuiet(elfSock);
                postDone(main, cb, false,
                        "ELF sent (" + (sentBytes / 1024) + " KB) to " + sentIp + ":" + PS5_ELF_PORT + ".");
                return;
            }

            postProgress(main, cb, "ELF sent — waiting for USB-C handshake...");
            String lastLine = drainPs5Output(elfSock, isHostReady, HOST_READY_WAIT_MS);
            closeQuiet(elfSock);
            if (isHostReady.getAsBoolean()) {
                postDone(main, cb, true, "Connected to PS5 over USB-C.");
            } else if (lastLine != null && !lastLine.isEmpty()) {
                postDone(main, cb, false,
                        "ELF sent to " + sentIp + " (" + lastLine + ") — waiting for USB-C handshake.");
            } else {
                postDone(main, cb, false,
                        "ELF sent to " + sentIp + ":" + PS5_ELF_PORT + " — waiting for USB-C cable / handshake.");
            }
        } catch (Exception e) {
            Log.w(TAG, "[setup] failed", e);
            String msg = e.getMessage();
            postDone(main, cb, false, "Setup failed: " + (msg != null && !msg.isEmpty() ? msg : e.getClass().getSimpleName()));
        } finally {
            if (target != null) {
                closeQuiet(target.socket);
            }
        }
    }

    private static String ensureDaemonRunning(Context ctx, BoolSupplier isDaemonConnected,
                                              Handler main, Callback cb) {
        postProgress(main, cb, "Checking tablet USB daemon (127.0.0.1:" + DAEMON_PORT + ")...");
        if (isDaemonConnected != null && isDaemonConnected.getAsBoolean()) {
            postProgress(main, cb, "Tablet USB daemon already connected.");
            return null;
        }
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
            if ((isDaemonConnected != null && isDaemonConnected.getAsBoolean())
                    || probeTcp(DAEMON_HOST, DAEMON_PORT, 250)) {
                postProgress(main, cb, "Tablet USB daemon started on 127.0.0.1:" + DAEMON_PORT + ".");
                return null;
            }
            sleepQuiet(200);
        }
        return "USB daemon did not open 127.0.0.1:" + DAEMON_PORT + ". Check " + REMOTE_LOG + " on the tablet.";
    }

    private static LocalNet collectLocalNets() {
        LocalNet net = new LocalNet();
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
                    net.ownIps.add(ip);
                    int dot = ip.lastIndexOf('.');
                    if (dot > 0) {
                        String prefix = ip.substring(0, dot);
                        if (!net.prefixes.contains(prefix)) net.prefixes.add(prefix);
                    }
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "[setup] interface enum failed", e);
        }
        return net;
    }

    private static Set<String> readArpNeighbors() {
        Set<String> neighbors = new LinkedHashSet<>();
        try (BufferedReader br = new BufferedReader(new FileReader("/proc/net/arp"))) {
            String line = br.readLine(); // header
            while ((line = br.readLine()) != null) {
                String[] parts = line.trim().split("\\s+");
                if (parts.length < 4) continue;
                String ip = parts[0];
                String flags = parts[2];
                if ("0x0".equals(flags)) continue;
                if (ip.startsWith("127.") || ip.startsWith("169.254.")) continue;
                neighbors.add(ip);
            }
        } catch (Exception e) {
            Log.d(TAG, "[setup] /proc/net/arp unavailable: " + e.getMessage());
        }
        return neighbors;
    }

    private static FoundSocket scanLanForPs5(Handler main, Callback cb, LocalNet localNet, String skipIp) {
        if (localNet.prefixes.isEmpty()) {
            Log.w(TAG, "[setup] no active LAN IPv4 interface to scan");
            return null;
        }

        Set<String> seen = new LinkedHashSet<>();
        List<String> candidates = new ArrayList<>();

        // Wave 1 priority: recently seen ARP neighbors on our LAN.
        for (String arpIp : readArpNeighbors()) {
            if (localNet.ownIps.contains(arpIp) || arpIp.equals(skipIp)) continue;
            if (seen.add(arpIp)) candidates.add(arpIp);
        }

        // Remaining hosts across every active /24 subnet.
        StringBuilder prefixList = new StringBuilder();
        for (String prefix : localNet.prefixes) {
            if (prefixList.length() > 0) prefixList.append(", ");
            prefixList.append(prefix).append(".0/24");
            for (int i = 1; i <= 254; ++i) {
                String candidate = prefix + "." + i;
                if (localNet.ownIps.contains(candidate) || candidate.equals(skipIp)) continue;
                if (seen.add(candidate)) candidates.add(candidate);
            }
        }

        if (skipIp != null) {
            postProgress(main, cb, "PS5 not at " + skipIp + " — scanning " + prefixList + ":" + PS5_ELF_PORT + "...");
        } else {
            postProgress(main, cb, "Scanning " + prefixList + ":" + PS5_ELF_PORT + " for PS5...");
        }

        return parallelConnect(candidates, PS5_ELF_PORT, SCAN_CONNECT_TIMEOUT_MS, SCAN_THREADS);
    }

    private static FoundSocket parallelConnect(List<String> ips, int port, int timeoutMs, int threads) {
        if (ips.isEmpty()) return null;
        ExecutorService pool = Executors.newFixedThreadPool(Math.min(threads, ips.size()));
        AtomicReference<FoundSocket> found = new AtomicReference<>(null);
        CountDownLatch latch = new CountDownLatch(ips.size());
        for (String ip : ips) {
            pool.execute(() -> {
                Socket s = null;
                try {
                    if (found.get() == null) {
                        s = connectTcp(ip, port, timeoutMs);
                        if (s != null) {
                            FoundSocket winner = new FoundSocket(ip, s);
                            if (found.compareAndSet(null, winner)) {
                                s = null; // ownership transferred to `found`
                            }
                        }
                    }
                } finally {
                    closeQuiet(s);
                    latch.countDown();
                }
            });
        }
        try {
            long waitDeadline = System.currentTimeMillis() + SCAN_DEADLINE_MS;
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
        Socket s = connectTcp(host, port, timeoutMs);
        if (s != null) {
            closeQuiet(s);
            return true;
        }
        return false;
    }

    private static Socket connectTcp(String host, int port, int timeoutMs) {
        Socket s = new Socket();
        try {
            s.connect(new InetSocketAddress(host, port), timeoutMs);
            return s;
        } catch (IOException e) {
            closeQuiet(s);
            return null;
        }
    }

    private static void closeQuiet(Socket s) {
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {}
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

    private static long streamAssetToSocket(Context ctx, String assetName, Socket sock)
            throws IOException {
        long total = 0;
        sock.setTcpNoDelay(true);
        sock.setSoTimeout(10000);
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
        return total;
    }

    private static String drainPs5Output(Socket sock, BoolSupplier isHostReady, long timeoutMs) {
        String lastLine = null;
        long deadline = System.currentTimeMillis() + timeoutMs;
        try {
            sock.setSoTimeout(250);
            BufferedReader br = new BufferedReader(
                    new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
            StringBuilder lineBuf = new StringBuilder();
            while (System.currentTimeMillis() < deadline) {
                if (isHostReady != null && isHostReady.getAsBoolean()) break;
                try {
                    int ch = br.read();
                    if (ch < 0) {
                        if (lineBuf.length() > 0) {
                            String l = lineBuf.toString().trim();
                            if (!l.isEmpty()) {
                                Log.i(TAG, "[ps5] " + l);
                                lastLine = l;
                            }
                        }
                        break;
                    }
                    if (ch == '\n' || ch == '\r') {
                        if (lineBuf.length() > 0) {
                            String l = lineBuf.toString().trim();
                            lineBuf.setLength(0);
                            if (!l.isEmpty()) {
                                Log.i(TAG, "[ps5] " + l);
                                lastLine = l;
                            }
                        }
                    } else if (lineBuf.length() < 240) {
                        lineBuf.append((char) ch);
                    }
                } catch (java.net.SocketTimeoutException ignored) {
                    // loop to re-check isHostReady & deadline
                }
            }
        } catch (IOException ignored) {}
        if (isHostReady != null && !isHostReady.getAsBoolean()) {
            long rem = deadline - System.currentTimeMillis();
            if (rem > 0) waitForHostReady(isHostReady, Math.min(rem, 1500));
        }
        return lastLine;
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
