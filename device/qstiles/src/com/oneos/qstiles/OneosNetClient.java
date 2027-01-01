package com.oneos.qstiles;

import android.content.Context;
import android.provider.Settings;
import android.util.Log;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Map;

final class OneosNetClient {
    private static final String HOST = "127.0.0.1";
    private static final int PORT = 47391;

    static String send(Context ctx, String cmd) {
        String tok = null;
        try {
            tok = Settings.Global.getString(ctx.getContentResolver(), "oneos_net_tok");
        } catch (Throwable t) {
            Log.e("OneosNetClient", "getString tok err", t);
            return "ERR tok_ex_" + t.getClass().getSimpleName();
        }
        if (tok == null || tok.isEmpty()) {
            Log.e("OneosNetClient", "tok empty");
            return "ERR tok_empty";
        }

        try (Socket sock = new Socket()) {
            sock.connect(new InetSocketAddress(HOST, PORT), 1500);
            sock.setSoTimeout(10000);
            OutputStream os = sock.getOutputStream();
            os.write(("AUTH " + tok + " " + cmd + "\n").getBytes(StandardCharsets.US_ASCII));
            os.flush();
            BufferedReader br = new BufferedReader(new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
            String first = br.readLine();
            if (first == null) return "ERR eof";
            if (!"OK_LIST".equals(first)) {
                return first;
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
            Log.e("OneosNetClient", "send err cmd=" + cmd, t);
            return "ERR " + t.getClass().getSimpleName() + ":" + t.getMessage();
        }
    }

    static Map<String, String> parseKv(String line) {
        Map<String, String> m = new HashMap<>();
        if (line == null) return m;
        int sp = line.indexOf(' ');
        String body = (sp >= 0) ? line.substring(sp + 1) : line;
        for (String tok : body.trim().split("\\s+")) {
            int eq = tok.indexOf('=');
            if (eq > 0) m.put(tok.substring(0, eq), tok.substring(eq + 1));
        }
        return m;
    }

    static String formatSimType(String raw) {
        if ("esim".equalsIgnoreCase(raw)) return "eSIM";
        if ("physical".equalsIgnoreCase(raw)) return "Physical";
        return "";
    }
}
