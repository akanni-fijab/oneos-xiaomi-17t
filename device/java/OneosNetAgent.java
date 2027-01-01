import android.content.AttributionSource;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkAgent;
import android.net.NetworkAgentConfig;
import android.net.NetworkCapabilities;
import android.net.NetworkProvider;
import android.net.RouteInfo;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.util.Log;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.Arrays;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.Map;

/**
 * OneOS Guest NetworkAgent & Host Toggle Controller (runs inside isolated guest via app_process64).
 *
 * - Talks to host `oneos-net-ctl` over `/data/oneos_ipc/net_ctl.sock` (root-only 0600).
 * - Dynamically registers TRANSPORT_WIFI, TRANSPORT_CELLULAR, or unregisters when offline.
 * - Mirrors non-PII network & SIM state into guest Settings.Global (`oneos_net_*`, `oneos_sim_*`).
 * - Exposes a loopback-only authenticated bridge on 127.0.0.1:47391 for `com.oneos.qstiles`
 *   (peer UID checked against /proc/net/tcp + per-boot 128-bit random token in `oneos_net_tok`).
 * - Keeps a slow 5 s fallback poll for `Settings.Secure oneos_net_cmd` and passive state sync.
 */
public final class OneosNetAgent {
    private static final String TAG = "Oneos-NetAgent";
    private static final String CTL_SOCK = "/data/oneos_ipc/net_ctl.sock";
    private static final int LOOPBACK_PORT = 47391;

    private static Context sCtx;
    private static Looper sLooper;
    private static Handler sHandler;
    private static ConnectivityManager sCm;
    private static NetworkProvider sProvider;
    private static OneosAgent sActiveAgent;
    private static String sActiveTransport = "none";
    private static String sLastStateSig = "";
    private static String sLastCmd = "";
    private static long sSeq = 0;
    private static String sAuthToken = "";
    private static volatile int sQsTilesUid = -1;
    private static final IBinder sToken = new Binder();
    private static Object sSettingsProvider = null;
    private static Method sProviderCall = null;
    private static AttributionSource sAttrSource = null;

    private static synchronized boolean ensureSettingsProvider() {
        if (sSettingsProvider != null && sProviderCall != null) return true;
        try {
            Class<?> amCls = Class.forName("android.app.ActivityManager");
            Object iam = amCls.getMethod("getService").invoke(null);
            if (iam == null) return false;
            Method getExt = iam.getClass().getMethod(
                    "getContentProviderExternal", String.class, int.class, IBinder.class, String.class);
            Object holder = getExt.invoke(iam, "settings", 0, sToken, "OneosNetAgent");
            if (holder == null) return false;
            Object prov = holder.getClass().getField("provider").get(holder);
            if (prov == null) return false;
            Method callM = null;
            for (Method m : prov.getClass().getMethods()) {
                if ("call".equals(m.getName()) && m.getParameterTypes().length == 5) {
                    callM = m;
                    break;
                }
            }
            if (callM == null) return false;
            sAttrSource = new AttributionSource.Builder(android.os.Process.myUid())
                    .setPackageName("com.android.shell")
                    .build();
            sSettingsProvider = prov;
            sProviderCall = callM;
            return true;
        } catch (Throwable t) {
            sSettingsProvider = null;
            sProviderCall = null;
            return false;
        }
    }

    private static String callSettings(String method, String key, String value) {
        if (ensureSettingsProvider()) {
            try {
                Bundle extras = new Bundle();
                if (value != null) extras.putString("value", value);
                Bundle res = (Bundle) sProviderCall.invoke(
                        sSettingsProvider, sAttrSource, "settings", method, key, extras);
                return (res != null) ? res.getString("value") : null;
            } catch (Throwable t) {
                sSettingsProvider = null;
                sProviderCall = null;
            }
        }
        return execSettingsCli(method, key, value);
    }

    private static String execSettingsCli(String method, String key, String value) {
        try {
            boolean isPut = method.startsWith("PUT_");
            String ns = method.substring(4).toLowerCase();
            String[] cmd = isPut
                    ? new String[]{"/system/bin/settings", "put", ns, key, value != null ? value : ""}
                    : new String[]{"/system/bin/settings", "get", ns, key};
            Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
            BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.US_ASCII));
            String line = br.readLine();
            p.waitFor();
            if ("null".equals(line)) return null;
            return line;
        } catch (Throwable t) {
            return null;
        }
    }

    private static final class OneosAgent extends NetworkAgent {
        OneosAgent(Context ctx, Looper looper, NetworkCapabilities nc,
                   LinkProperties lp, NetworkAgentConfig cfg, NetworkProvider provider) {
            super(ctx, looper, TAG, nc, lp, 60, cfg, provider);
        }

        @Override
        public void onNetworkUnwanted() {
        }
    }

    private static String queryCtlFull(String cmd) {
        LocalSocket sock = new LocalSocket();
        try {
            sock.connect(new LocalSocketAddress(CTL_SOCK, LocalSocketAddress.Namespace.FILESYSTEM));
            sock.setSoTimeout(10000);
            OutputStream os = sock.getOutputStream();
            os.write((cmd + "\n").getBytes(StandardCharsets.US_ASCII));
            os.flush();
            BufferedReader br = new BufferedReader(new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
            String first = br.readLine();
            if (first == null) return null;
            if (!"OK_LIST".equals(first)) {
                return first + "\n";
            }
            StringBuilder sb = new StringBuilder();
            sb.append(first).append('\n');
            String line;
            while ((line = br.readLine()) != null) {
                sb.append(line).append('\n');
                if ("END".equals(line)) break;
            }
            return sb.toString();
        } catch (Throwable t) {
            return null;
        } finally {
            try { sock.close(); } catch (Throwable ignored) {}
        }
    }

    private static String queryCtlLine(String cmd) {
        String res = queryCtlFull(cmd);
        if (res == null) return null;
        int nl = res.indexOf('\n');
        return (nl >= 0) ? res.substring(0, nl) : res;
    }

    private static Map<String, String> parseKv(String line) {
        Map<String, String> m = new HashMap<>();
        if (line == null || !line.startsWith("OK ")) return m;
        int nl = line.indexOf('\n');
        if (nl >= 0) line = line.substring(0, nl);
        for (String tok : line.substring(3).trim().split("\\s+")) {
            int eq = tok.indexOf('=');
            if (eq > 0) m.put(tok.substring(0, eq), tok.substring(eq + 1));
        }
        return m;
    }

    private static String detectActiveIface(boolean preferCell, Inet4Address[] outAddr) {
        String fallback = preferCell ? "ccmni0" : "wlan0";
        try {
            Enumeration<NetworkInterface> ifaces = NetworkInterface.getNetworkInterfaces();
            while (ifaces != null && ifaces.hasMoreElements()) {
                NetworkInterface nif = ifaces.nextElement();
                if (!nif.isUp() || nif.isLoopback()) continue;
                String name = nif.getName();
                Enumeration<InetAddress> addrs = nif.getInetAddresses();
                while (addrs.hasMoreElements()) {
                    InetAddress a = addrs.nextElement();
                    if (a instanceof Inet4Address && !a.isLoopbackAddress()) {
                        outAddr[0] = (Inet4Address) a;
                        if (preferCell && name.startsWith("ccmni")) return name;
                        if (!preferCell && (name.startsWith("wlan") || name.startsWith("eth"))) return name;
                    }
                }
            }
        } catch (Throwable ignored) {}
        return fallback;
    }

    private static OneosAgent buildAgent(boolean isCell) throws Exception {
        Inet4Address[] foundAddr = new Inet4Address[1];
        String iface = detectActiveIface(isCell, foundAddr);
        InetAddress localIp = foundAddr[0] != null
                ? foundAddr[0]
                : InetAddress.getByName("192.168.1.100");

        LinkProperties lp = new LinkProperties();
        lp.setInterfaceName(iface);

        Constructor<LinkAddress> laCtor = LinkAddress.class.getConstructor(InetAddress.class, int.class);
        lp.setLinkAddresses(Collections.singletonList(laCtor.newInstance(localIp, 24)));
        try {
            Class<?> ipPrefixCls = Class.forName("android.net.IpPrefix");
            Constructor<?> ipPrefixCtor = ipPrefixCls.getConstructor(InetAddress.class, int.class);
            Object zeroPrefix = ipPrefixCtor.newInstance(InetAddress.getByName("0.0.0.0"), 0);
            Constructor<RouteInfo> riCtor = RouteInfo.class.getConstructor(
                    ipPrefixCls, InetAddress.class, String.class);
            LinkProperties.class.getMethod("addRoute", RouteInfo.class)
                    .invoke(lp, riCtor.newInstance(zeroPrefix, null, iface));
        } catch (Throwable ignored) {}
        lp.setDnsServers(Arrays.asList(
                InetAddress.getByName("8.8.8.8"),
                InetAddress.getByName("1.1.1.1")));

        Class<?> ncBuilderCls = Class.forName("android.net.NetworkCapabilities$Builder");
        Object ncBuilder = ncBuilderCls.getConstructor().newInstance();
        Method addTransport = ncBuilderCls.getMethod("addTransportType", int.class);
        Method addCap = ncBuilderCls.getMethod("addCapability", int.class);
        addTransport.invoke(ncBuilder, isCell ? NetworkCapabilities.TRANSPORT_CELLULAR : NetworkCapabilities.TRANSPORT_WIFI);
        int[] baseCaps = isCell
                ? new int[] {
                    NetworkCapabilities.NET_CAPABILITY_INTERNET,
                    NetworkCapabilities.NET_CAPABILITY_TRUSTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_VPN,
                    NetworkCapabilities.NET_CAPABILITY_FOREGROUND,
                    NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED,
                    NetworkCapabilities.NET_CAPABILITY_VALIDATED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_ROAMING,
                    NetworkCapabilities.NET_CAPABILITY_NOT_CONGESTED,
                    28, 37,
                }
                : new int[] {
                    NetworkCapabilities.NET_CAPABILITY_INTERNET,
                    NetworkCapabilities.NET_CAPABILITY_NOT_METERED,
                    NetworkCapabilities.NET_CAPABILITY_TRUSTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_VPN,
                    NetworkCapabilities.NET_CAPABILITY_FOREGROUND,
                    NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED,
                    NetworkCapabilities.NET_CAPABILITY_VALIDATED,
                    NetworkCapabilities.NET_CAPABILITY_NOT_ROAMING,
                    NetworkCapabilities.NET_CAPABILITY_NOT_CONGESTED,
                    28, 37,
                };
        for (int c : baseCaps) {
            try { addCap.invoke(ncBuilder, c); } catch (Throwable ignored) {}
        }
        try {
            ncBuilderCls.getMethod("setLinkUpstreamBandwidthKbps", int.class).invoke(ncBuilder, isCell ? 50000 : 100000);
            ncBuilderCls.getMethod("setLinkDownstreamBandwidthKbps", int.class).invoke(ncBuilder, isCell ? 50000 : 100000);
        } catch (Throwable ignored) {}
        NetworkCapabilities nc = (NetworkCapabilities) ncBuilderCls.getMethod("build").invoke(ncBuilder);

        NetworkAgentConfig cfg = new NetworkAgentConfig.Builder()
                .setLegacyType(isCell ? ConnectivityManager.TYPE_MOBILE : ConnectivityManager.TYPE_WIFI)
                .setLegacyTypeName(isCell ? "MOBILE" : "WIFI")
                .build();
        return new OneosAgent(sCtx, sLooper, nc, lp, cfg, sProvider);
    }

    private static void unregisterAgent() {
        if (sActiveAgent != null) {
            try {
                Method m = NetworkAgent.class.getMethod("unregister");
                m.invoke(sActiveAgent);
            } catch (Throwable t) {
                try {
                    sActiveAgent.unregister();
                } catch (Throwable ignored) {}
            }
            sActiveAgent = null;
        }
    }

    private static synchronized void ensureTransport(String want) {
        if (want == null || want.isEmpty()) want = "none";
        if (want.equals(sActiveTransport) && (("none".equals(want)) || sActiveAgent != null)) return;
        unregisterAgent();
        sActiveTransport = "none";
        if ("wifi".equals(want) || "cell".equals(want)) {
            try {
                sActiveAgent = buildAgent("cell".equals(want));
                Network net = sActiveAgent.register();
                sActiveAgent.markConnected();
                sActiveTransport = want;
                System.out.println("ONEOS_NET_AGENT_ONLINE=1 transport=" + want + " net=" + net);
                System.out.flush();
                Log.i(TAG, "Registered guest NetworkAgent transport=" + want + " net=" + net);
            } catch (Throwable t) {
                System.err.println("ONEOS_NET_AGENT_ERR=" + t);
                System.err.flush();
                sActiveAgent = null;
            }
        } else {
            System.out.println("ONEOS_NET_AGENT_OFFLINE=1");
            System.out.flush();
        }
    }

    private static void putGlobal(String k, String v) {
        callSettings("PUT_global", k, v != null ? v : "");
    }

    private static synchronized void applyStatus(Map<String, String> kv) {
        if (kv.isEmpty()) return;
        String mode = kv.getOrDefault("mode", "guest");
        String wifi = kv.getOrDefault("wifi", "0");
        String wifiConn = kv.getOrDefault("wifi_conn", "0");
        String wifiAvail = kv.getOrDefault("wifi_avail", "1");
        String data = kv.getOrDefault("data", "0");
        String dataConn = kv.getOrDefault("data_conn", "0");
        String dataAvail = kv.getOrDefault("data_avail", "1");
        String active = kv.getOrDefault("active", "none");
        String simSub = kv.getOrDefault("sim_sub", "-1");
        String simType = kv.getOrDefault("sim_type", "unknown");
        String simNameB64 = kv.getOrDefault("sim_name_b64", "");

        ensureTransport(active);

        String sig = mode + "|" + wifi + "|" + wifiConn + "|" + wifiAvail + "|" +
                data + "|" + dataConn + "|" + dataAvail + "|" + active + "|" +
                simSub + "|" + simType + "|" + simNameB64;
        if (!sig.equals(sLastStateSig)) {
            sLastStateSig = sig;
            sSeq++;
            putGlobal("oneos_net_mode", mode);
            putGlobal("oneos_wifi_enabled", wifi);
            putGlobal("oneos_wifi_connected", wifiConn);
            putGlobal("oneos_wifi_available", wifiAvail);
            putGlobal("oneos_data_enabled", data);
            putGlobal("oneos_data_connected", dataConn);
            putGlobal("oneos_data_available", dataAvail);
            putGlobal("oneos_net_active", active);
            putGlobal("oneos_sim_sub", simSub);
            putGlobal("oneos_sim_type", simType);
            putGlobal("oneos_sim_name_b64", simNameB64);
            putGlobal("oneos_net_seq", String.valueOf(sSeq));
        }
    }

    private static void handleGuestCmd() {
        String raw = callSettings("GET_secure", "oneos_net_cmd", null);
        if (raw == null || raw.isEmpty() || raw.equals(sLastCmd)) return;
        sLastCmd = raw;
        String[] parts = raw.split(":");
        if (parts.length < 2) return;
        String target = parts[0];
        String action = parts[1];

        Map<String, String> cur = parseKv(queryCtlLine("STATUS"));
        int setVal;
        if ("1".equals(action)) setVal = 1;
        else if ("0".equals(action)) setVal = 0;
        else if ("toggle".equals(action)) {
            String key = "wifi".equals(target) ? "wifi" : "data";
            setVal = "1".equals(cur.getOrDefault(key, "0")) ? 0 : 1;
        } else {
            return;
        }

        String ctlCmd = "wifi".equals(target) ? ("SET_WIFI " + setVal)
                : ("data".equals(target) ? ("SET_DATA " + setVal) : null);
        if (ctlCmd == null) return;
        String line = queryCtlLine(ctlCmd);
        Map<String, String> next = parseKv(line);
        applyStatus(next);
        System.out.println("ONEOS_NET_CTL_CMD target=" + target + " val=" + setVal +
                " -> active=" + next.getOrDefault("active", "none"));
        System.out.flush();
    }

    private static String generateToken() {
        byte[] raw = new byte[16];
        new SecureRandom().nextBytes(raw);
        StringBuilder sb = new StringBuilder(32);
        for (byte b : raw) {
            sb.append(Character.forDigit((b >> 4) & 0xF, 16));
            sb.append(Character.forDigit(b & 0xF, 16));
        }
        return sb.toString();
    }

    private static int getQsTilesUid() {
        int cached = sQsTilesUid;
        if (cached > 0) return cached;
        try {
            PackageManager pm = sCtx.getPackageManager();
            if (pm != null) {
                int uid = pm.getPackageUid("com.oneos.qstiles", 0);
                if (uid > 0) {
                    sQsTilesUid = uid;
                    return uid;
                }
            }
        } catch (Throwable ignored) {}
        try (BufferedReader br = new BufferedReader(new FileReader("/data/system/packages.list"))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.startsWith("com.oneos.qstiles ")) {
                    String[] cols = line.split("\\s+");
                    if (cols.length >= 2) {
                        int uid = Integer.parseInt(cols[1]);
                        if (uid > 0) {
                            sQsTilesUid = uid;
                            return uid;
                        }
                    }
                }
            }
        } catch (Throwable ignored) {}
        return -1;
    }

    private static int lookupPortUid(String path, String wantLocal4, String wantLocal6, String portHex) {
        try (BufferedReader br = new BufferedReader(new FileReader(path))) {
            String line = br.readLine(); // header
            while ((line = br.readLine()) != null) {
                String[] cols = line.trim().split("\\s+");
                if (cols.length < 8) continue;
                String loc = cols[1];
                String rem = cols[2];
                if ((wantLocal4.equalsIgnoreCase(loc) || wantLocal6.equalsIgnoreCase(loc)) &&
                        rem.endsWith(":" + portHex)) {
                    return Integer.parseInt(cols[7]);
                }
            }
        } catch (Throwable ignored) {}
        return -1;
    }

    private static int findLoopbackPeerUid(int clientPort) {
        String pHex = String.format("%04X", clientPort & 0xFFFF);
        String srvHex = String.format("%04X", LOOPBACK_PORT);
        String want4 = "0100007F:" + pHex;
        String want6 = "0000000000000000FFFF00000100007F:" + pHex;
        int u = lookupPortUid("/proc/net/tcp", want4, want6, srvHex);
        if (u >= 0) return u;
        return lookupPortUid("/proc/net/tcp6", want4, want6, srvHex);
    }

    private static boolean isAllowedCmd(String cmd) {
        return "STATUS".equals(cmd) ||
                "WIFI_SCAN".equals(cmd) ||
                "SIM_LIST".equals(cmd) ||
                cmd.startsWith("SET_WIFI ") ||
                cmd.startsWith("SET_DATA ") ||
                cmd.startsWith("WIFI_CONNECT ") ||
                cmd.startsWith("SIM_SET_DATA ");
    }

    private static void startLoopbackBridge() {
        sAuthToken = generateToken();
        putGlobal("oneos_net_tok", sAuthToken);
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                try (ServerSocket srv = new ServerSocket(LOOPBACK_PORT, 8, InetAddress.getByName("127.0.0.1"))) {
                    System.out.println("ONEOS_NET_TCP_READY port=" + LOOPBACK_PORT);
                    System.out.flush();
                    for (;;) {
                        Socket cli = srv.accept();
                        try {
                            cli.setSoTimeout(10000);
                            int peerUid = findLoopbackPeerUid(cli.getPort());
                            int qsUid = getQsTilesUid();
                            boolean uidOk = (peerUid == 0 || peerUid == 2000 || (qsUid > 0 && peerUid == qsUid));
                            BufferedReader br = new BufferedReader(new InputStreamReader(cli.getInputStream(), StandardCharsets.US_ASCII));
                            OutputStream os = cli.getOutputStream();
                            String line = br.readLine();
                            if (!uidOk || line == null || !line.startsWith("AUTH ")) {
                                System.out.println("ONEOS_NET_TCP_REJECT reason=uid_or_hdr peerUid=" + peerUid + " qsUid=" + qsUid);
                                System.out.flush();
                                os.write("ERR unauthorized\n".getBytes(StandardCharsets.US_ASCII));
                                os.flush();
                                continue;
                            }
                            String rest = line.substring(5);
                            int sp = rest.indexOf(' ');
                            if (sp <= 0) {
                                os.write("ERR bad_auth\n".getBytes(StandardCharsets.US_ASCII));
                                os.flush();
                                continue;
                            }
                            String tok = rest.substring(0, sp);
                            String cmd = rest.substring(sp + 1).trim();
                            if (!sAuthToken.equals(tok) || !isAllowedCmd(cmd)) {
                                os.write("ERR forbidden\n".getBytes(StandardCharsets.US_ASCII));
                                os.flush();
                                continue;
                            }
                            String reply = queryCtlFull(cmd);
                            if (reply == null) {
                                os.write("ERR ctl_unavailable\n".getBytes(StandardCharsets.US_ASCII));
                                os.flush();
                                continue;
                            }
                            os.write(reply.getBytes(StandardCharsets.UTF_8));
                            os.flush();
                            if (reply.startsWith("OK ")) {
                                final Map<String, String> kv = parseKv(reply);
                                if (!kv.isEmpty()) {
                                    sHandler.post(new Runnable() {
                                        @Override
                                        public void run() {
                                            applyStatus(kv);
                                        }
                                    });
                                }
                            }
                        } catch (Throwable ignored) {
                        } finally {
                            try { cli.close(); } catch (Throwable ignored) {}
                        }
                    }
                } catch (Throwable e) {
                    System.err.println("ONEOS_NET_TCP_ERR=" + e);
                    System.err.flush();
                }
            }
        }, "OneosNetTcp");
        t.setDaemon(true);
        t.start();
    }

    public static void main(String[] args) {
        try {
            Looper.prepareMainLooper();
            sLooper = Looper.myLooper();
            sHandler = new Handler(sLooper);
            Class<?> atCls = Class.forName("android.app.ActivityThread");
            Object at = atCls.getMethod("systemMain").invoke(null);
            sCtx = (Context) atCls.getMethod("getSystemContext").invoke(at);

            sProvider = new NetworkProvider(sCtx, sLooper, "OneOS-Net");
            sCm = (ConnectivityManager) sCtx.getSystemService(Context.CONNECTIVITY_SERVICE);
            try {
                ConnectivityManager.class.getMethod("registerNetworkProvider", NetworkProvider.class)
                        .invoke(sCm, sProvider);
            } catch (Throwable ignored) {}

            // Initial query: wait briefly for net_ctl.sock on cold start; fall back to static Wi-Fi.
            Map<String, String> initKv = null;
            for (int i = 0; i < 10; i++) {
                String line = queryCtlLine("STATUS");
                if (line != null && line.startsWith("OK ")) {
                    initKv = parseKv(line);
                    break;
                }
                Thread.sleep(150);
            }
            if (initKv == null || initKv.isEmpty()) {
                ensureTransport("wifi");
            } else {
                applyStatus(initKv);
            }

            // Ignore any stale command left from a previous session.
            String staleCmd = callSettings("GET_secure", "oneos_net_cmd", null);
            if (staleCmd != null) sLastCmd = staleCmd;

            startLoopbackBridge();

            final Runnable cmdPoll = new Runnable() {
                @Override
                public void run() {
                    try {
                        handleGuestCmd();
                        String line = queryCtlLine("STATUS");
                        if (line != null && line.startsWith("OK ")) {
                            applyStatus(parseKv(line));
                        }
                    } catch (Throwable t) {
                        System.err.println("ONEOS_NET_AGENT_POLL_WARN=" + t);
                    }
                    sHandler.postDelayed(this, 5000L);
                }
            };
            sHandler.postDelayed(cmdPoll, 5000L);

            Looper.loop();
        } catch (Throwable t) {
            System.err.println("ONEOS_NET_AGENT_ERR=" + t);
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }
}
