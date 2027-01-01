package com.oneos.qstiles;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.util.Base64;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

public final class NetworkPickerActivity extends Activity {
    private final Handler mMain = new Handler(Looper.getMainLooper());
    private TextView mModeBadge;
    private TextView mStatusText;
    private Switch mDataSwitch;
    private Switch mWifiSwitch;
    private LinearLayout mSimContainer;
    private LinearLayout mWifiCard;
    private LinearLayout mApContainer;
    private Button mScanBtn;
    private boolean mSuppressToggle = false;
    private String mMode = "guest";

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable rounded(int bgColor, int radiusDp, int strokeColor) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(bgColor);
        d.setCornerRadius(dp(radiusDp));
        if (strokeColor != 0) d.setStroke(dp(1), strokeColor);
        return d;
    }

    private boolean isDark() {
        int ui = getResources().getConfiguration().uiMode & 0x30;
        return ui == 0x20;
    }

    private static String decodeB64(String b64) {
        if (b64 == null || b64.isEmpty()) return "";
        try {
            return new String(Base64.decode(b64, Base64.DEFAULT), StandardCharsets.UTF_8);
        } catch (Throwable t) {
            return "";
        }
    }

    private static String encodeB64(String s) {
        return Base64.encodeToString(s.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        super.onCreate(savedInstanceState);
        if (getActionBar() != null) getActionBar().hide();
        boolean dark = isDark();
        int bg = dark ? Color.parseColor("#0D1117") : Color.parseColor("#F3F5F9");
        int card = dark ? Color.parseColor("#161B22") : Color.WHITE;
        int stroke = dark ? Color.parseColor("#30363D") : Color.parseColor("#DDE3EC");
        int fg = dark ? Color.parseColor("#F0F6FC") : Color.parseColor("#111827");
        int muted = dark ? Color.parseColor("#8B949E") : Color.parseColor("#5B6574");
        int accent = Color.parseColor("#2563EB");

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(bg);
        scroll.setFitsSystemWindows(true);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(16), dp(24), dp(16), dp(28));
        scroll.addView(root);

        // Header
        LinearLayout hdr = new LinearLayout(this);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setGravity(Gravity.CENTER_VERTICAL);
        TextView title = new TextView(this);
        title.setText("OneOS Network");
        title.setTextSize(22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setTextColor(fg);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        hdr.addView(title, tlp);

        mModeBadge = new TextView(this);
        mModeBadge.setText("Guest Mode");
        mModeBadge.setTextSize(12);
        mModeBadge.setTypeface(Typeface.DEFAULT_BOLD);
        mModeBadge.setTextColor(accent);
        mModeBadge.setPadding(dp(10), dp(4), dp(10), dp(4));
        mModeBadge.setBackground(rounded(Color.parseColor("#222563EB"), 12, 0));
        hdr.addView(mModeBadge);
        root.addView(hdr);

        mStatusText = new TextView(this);
        mStatusText.setText("Checking host network bridge...");
        mStatusText.setTextSize(13);
        mStatusText.setTextColor(muted);
        mStatusText.setPadding(0, dp(4), 0, dp(14));
        root.addView(mStatusText);

        // Mobile Data & SIM Card
        LinearLayout simCard = new LinearLayout(this);
        simCard.setOrientation(LinearLayout.VERTICAL);
        simCard.setBackground(rounded(card, 18, stroke));
        simCard.setPadding(dp(16), dp(14), dp(16), dp(14));
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        clp.bottomMargin = dp(14);
        root.addView(simCard, clp);

        LinearLayout dataRow = new LinearLayout(this);
        dataRow.setOrientation(LinearLayout.HORIZONTAL);
        dataRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView dataLabel = new TextView(this);
        dataLabel.setText("Mobile Data & SIM");
        dataLabel.setTextSize(16);
        dataLabel.setTypeface(Typeface.DEFAULT_BOLD);
        dataLabel.setTextColor(fg);
        dataRow.addView(dataLabel, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        mDataSwitch = new Switch(this);
        mDataSwitch.setOnCheckedChangeListener((b, checked) -> {
            if (mSuppressToggle) return;
            runCtl("SET_DATA " + (checked ? "1" : "0"), true);
        });
        dataRow.addView(mDataSwitch);
        simCard.addView(dataRow);

        mSimContainer = new LinearLayout(this);
        mSimContainer.setOrientation(LinearLayout.VERTICAL);
        mSimContainer.setPadding(0, dp(10), 0, 0);
        simCard.addView(mSimContainer);

        // Wi-Fi Card
        mWifiCard = new LinearLayout(this);
        mWifiCard.setOrientation(LinearLayout.VERTICAL);
        mWifiCard.setBackground(rounded(card, 18, stroke));
        mWifiCard.setPadding(dp(16), dp(14), dp(16), dp(14));
        root.addView(mWifiCard, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        LinearLayout wifiRow = new LinearLayout(this);
        wifiRow.setOrientation(LinearLayout.HORIZONTAL);
        wifiRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView wifiLabel = new TextView(this);
        wifiLabel.setText("Wi-Fi Networks");
        wifiLabel.setTextSize(16);
        wifiLabel.setTypeface(Typeface.DEFAULT_BOLD);
        wifiLabel.setTextColor(fg);
        wifiRow.addView(wifiLabel, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        mScanBtn = new Button(this);
        mScanBtn.setText("Scan");
        mScanBtn.setAllCaps(false);
        mScanBtn.setTextSize(13);
        mScanBtn.setOnClickListener(v -> scanWifi());
        wifiRow.addView(mScanBtn);

        mWifiSwitch = new Switch(this);
        mWifiSwitch.setOnCheckedChangeListener((b, checked) -> {
            if (mSuppressToggle) return;
            runCtl("SET_WIFI " + (checked ? "1" : "0"), true);
        });
        wifiRow.addView(mWifiSwitch);
        mWifiCard.addView(wifiRow);

        mApContainer = new LinearLayout(this);
        mApContainer.setOrientation(LinearLayout.VERTICAL);
        mApContainer.setPadding(0, dp(10), 0, 0);
        mWifiCard.addView(mApContainer);

        setContentView(scroll);
        loadAll();
    }

    private void loadAll() {
        new Thread(() -> {
            String st = OneosNetClient.send(getApplicationContext(), "STATUS");
            Map<String, String> kv = OneosNetClient.parseKv(st);
            mMain.post(() -> applyStatusUi(kv));
            if (kv.isEmpty()) return;
            if ("guest".equals(kv.getOrDefault("mode", "guest"))) {
                String simResp = OneosNetClient.send(getApplicationContext(), "SIM_LIST");
                mMain.post(() -> renderSims(simResp));
                if ("1".equals(kv.getOrDefault("wifi", "0"))) {
                    scanWifi();
                } else {
                    mMain.post(() -> showApMessage("Turn on Wi-Fi to scan nearby networks."));
                }
            }
        }).start();
    }

    private void applyStatusUi(Map<String, String> kv) {
        boolean dark = isDark();
        int fg = dark ? Color.parseColor("#F0F6FC") : Color.parseColor("#111827");
        int muted = dark ? Color.parseColor("#8B949E") : Color.parseColor("#5B6574");

        if (kv.isEmpty()) {
            mStatusText.setText("Host network bridge unavailable.");
            return;
        }
        mMode = kv.getOrDefault("mode", "guest");
        boolean isNative = "native".equals(mMode);
        mModeBadge.setText(isNative ? "Native Mode" : "Guest Mode");
        mModeBadge.setTextColor(isNative ? Color.parseColor("#18A96A") : Color.parseColor("#2563EB"));
        mModeBadge.setBackground(rounded(Color.parseColor(isNative ? "#2218A96A" : "#222563EB"), 12, 0));

        String active = kv.getOrDefault("active", "none");
        String simType = OneosNetClient.formatSimType(kv.getOrDefault("sim_type", ""));
        mStatusText.setText("Active: " + active.toUpperCase() + (simType.isEmpty() ? "" : " \u2022 Data SIM: " + simType));

        mSuppressToggle = true;
        boolean dataAvail = "1".equals(kv.getOrDefault("data_avail", "1"));
        mDataSwitch.setEnabled(dataAvail);
        mDataSwitch.setChecked("1".equals(kv.getOrDefault("data", "0")));
        mWifiSwitch.setEnabled(!isNative);
        mWifiSwitch.setChecked("1".equals(kv.getOrDefault("wifi", "0")));
        mScanBtn.setEnabled(!isNative);
        mSuppressToggle = false;

        if (isNative) {
            mSimContainer.removeAllViews();
            TextView tv = new TextView(this);
            tv.setText("In Native Mode, choose Physical SIM or eSIM in the OneOS 17T companion app before booting. The switch above gates live mobile data if signal is active.");
            tv.setTextSize(13);
            tv.setTextColor(muted);
            mSimContainer.addView(tv);

            mApContainer.removeAllViews();
            TextView wtv = new TextView(this);
            wtv.setText("Host Wi-Fi is paused while LineageOS owns the hardware directly. Switch back to HyperOS 4 (or use Guest Mode) to pick a different Wi-Fi network.");
            wtv.setTextSize(13);
            wtv.setTextColor(fg);
            mApContainer.addView(wtv);
        }
    }

    private void runCtl(String cmd, boolean reloadAfter) {
        new Thread(() -> {
            String resp = OneosNetClient.send(getApplicationContext(), cmd);
            mMain.post(() -> {
                if (resp == null || !resp.startsWith("OK ")) {
                    Toast.makeText(this, "Command failed: " + (resp == null ? "no reply" : resp.trim()), Toast.LENGTH_SHORT).show();
                } else {
                    applyStatusUi(OneosNetClient.parseKv(resp));
                    if (reloadAfter && "guest".equals(mMode)) {
                        loadAll();
                    }
                }
            });
        }).start();
    }

    private void renderSims(String raw) {
        boolean dark = isDark();
        int fg = dark ? Color.parseColor("#F0F6FC") : Color.parseColor("#111827");
        int muted = dark ? Color.parseColor("#8B949E") : Color.parseColor("#5B6574");
        int rowBg = dark ? Color.parseColor("#0D1117") : Color.parseColor("#F6F8FC");
        int activeBg = dark ? Color.parseColor("#1E3A5F") : Color.parseColor("#DBEAFE");

        mSimContainer.removeAllViews();
        if (raw == null || !raw.startsWith("OK_LIST")) {
            TextView tv = new TextView(this);
            tv.setText("No active SIM subscriptions reported.");
            tv.setTextSize(13);
            tv.setTextColor(muted);
            mSimContainer.addView(tv);
            return;
        }
        String[] lines = raw.split("\n");
        int shown = 0;
        for (String line : lines) {
            if (!line.startsWith("SIM ")) continue;
            Map<String, String> m = OneosNetClient.parseKv(line);
            final int subId;
            final int slot;
            try {
                subId = Integer.parseInt(m.getOrDefault("sub", "-1"));
                slot = Integer.parseInt(m.getOrDefault("slot", "-1"));
            } catch (NumberFormatException e) {
                continue;
            }
            if (subId < 0) continue;
            String typeLabel = "esim".equals(m.get("type")) ? "eSIM" : "Physical SIM";
            boolean isDef = "1".equals(m.get("def_data"));
            String name = decodeB64(m.get("name_b64"));
            if (name.isEmpty()) name = typeLabel;

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(11), dp(12), dp(11));
            row.setBackground(rounded(isDef ? activeBg : rowBg, 12, 0));
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            rlp.bottomMargin = dp(8);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView main = new TextView(this);
            main.setText(typeLabel + " (Slot " + (slot + 1) + ")");
            main.setTextSize(14);
            main.setTypeface(Typeface.DEFAULT_BOLD);
            main.setTextColor(fg);
            col.addView(main);

            TextView sub = new TextView(this);
            sub.setText(name + (isDef ? " \u2022 Active Data SIM" : " \u2022 Tap to use for data"));
            sub.setTextSize(12);
            sub.setTextColor(muted);
            col.addView(sub);
            row.addView(col, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

            TextView mark = new TextView(this);
            mark.setText(isDef ? "ACTIVE" : "USE");
            mark.setTextSize(11);
            mark.setTypeface(Typeface.DEFAULT_BOLD);
            mark.setTextColor(isDef ? Color.parseColor("#2563EB") : muted);
            row.addView(mark);

            if (!isDef) {
                row.setOnClickListener(v -> {
                    Toast.makeText(this, "Switching data SIM to " + typeLabel + "...", Toast.LENGTH_SHORT).show();
                    runCtl("SIM_SET_DATA " + subId, true);
                });
            }
            mSimContainer.addView(row, rlp);
            shown++;
        }
        if (shown == 0) {
            TextView tv = new TextView(this);
            tv.setText("No active SIM cards found.");
            tv.setTextSize(13);
            tv.setTextColor(muted);
            mSimContainer.addView(tv);
        }
    }

    private void showApMessage(String msg) {
        int muted = isDark() ? Color.parseColor("#8B949E") : Color.parseColor("#5B6574");
        mApContainer.removeAllViews();
        TextView tv = new TextView(this);
        tv.setText(msg);
        tv.setTextSize(13);
        tv.setTextColor(muted);
        mApContainer.addView(tv);
    }

    private void scanWifi() {
        mMain.post(() -> {
            mScanBtn.setEnabled(false);
            showApMessage("Scanning nearby Wi-Fi networks...");
        });
        new Thread(() -> {
            String raw = OneosNetClient.send(getApplicationContext(), "WIFI_SCAN");
            mMain.post(() -> {
                mScanBtn.setEnabled(!"native".equals(mMode));
                renderAps(raw);
            });
        }).start();
    }

    private void renderAps(String raw) {
        boolean dark = isDark();
        int fg = dark ? Color.parseColor("#F0F6FC") : Color.parseColor("#111827");
        int muted = dark ? Color.parseColor("#8B949E") : Color.parseColor("#5B6574");
        int rowBg = dark ? Color.parseColor("#0D1117") : Color.parseColor("#F6F8FC");
        int connBg = dark ? Color.parseColor("#163529") : Color.parseColor("#DCFCE7");

        mApContainer.removeAllViews();
        if (raw == null || !raw.startsWith("OK_LIST")) {
            showApMessage("Scan unavailable right now.");
            return;
        }
        List<Map<String, String>> list = new ArrayList<>();
        for (String line : raw.split("\n")) {
            if (line.startsWith("AP ")) list.add(OneosNetClient.parseKv(line));
        }
        if (list.isEmpty()) {
            showApMessage("No Wi-Fi networks found.");
            return;
        }
        for (Map<String, String> ap : list) {
            final String ssid = decodeB64(ap.get("ssid_b64"));
            if (ssid.isEmpty()) continue;
            final String sec = ap.getOrDefault("sec", "open");
            final boolean conn = "1".equals(ap.get("conn"));
            final boolean saved = "1".equals(ap.get("saved"));
            final String rssi = ap.getOrDefault("rssi", "-90");

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(10), dp(12), dp(10));
            row.setBackground(rounded(conn ? connBg : rowBg, 12, 0));
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            rlp.bottomMargin = dp(8);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView tvSsid = new TextView(this);
            tvSsid.setText(ssid);
            tvSsid.setTextSize(14);
            tvSsid.setTypeface(Typeface.DEFAULT_BOLD);
            tvSsid.setTextColor(fg);
            col.addView(tvSsid);

            String meta = sec.toUpperCase() + " \u2022 " + rssi + " dBm";
            if (conn) meta += " \u2022 Connected";
            else if (saved) meta += " \u2022 Saved";
            TextView tvMeta = new TextView(this);
            tvMeta.setText(meta);
            tvMeta.setTextSize(12);
            tvMeta.setTextColor(muted);
            col.addView(tvMeta);
            row.addView(col, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

            TextView badge = new TextView(this);
            badge.setText(conn ? "ON" : "JOIN");
            badge.setTextSize(11);
            badge.setTypeface(Typeface.DEFAULT_BOLD);
            badge.setTextColor(conn ? Color.parseColor("#18A96A") : Color.parseColor("#2563EB"));
            row.addView(badge);

            row.setOnClickListener(v -> onSelectAp(ssid, sec, saved));
            mApContainer.addView(row, rlp);
        }
    }

    private void onSelectAp(String ssid, String sec, boolean saved) {
        if ("open".equals(sec) || "owe".equals(sec)) {
            connectWifi(ssid, sec, "");
            return;
        }
        if ("eap".equals(sec)) {
            Toast.makeText(this, "Enterprise (EAP) Wi-Fi must be configured on HyperOS 4.", Toast.LENGTH_LONG).show();
            return;
        }
        if (saved) {
            new AlertDialog.Builder(this)
                    .setTitle(ssid)
                    .setMessage("Saved network. Connect directly or enter a new password?")
                    .setPositiveButton("Connect", (d, w) -> connectWifi(ssid, sec, ""))
                    .setNeutralButton("Password", (d, w) -> promptPassword(ssid, sec))
                    .setNegativeButton("Cancel", null)
                    .show();
            return;
        }
        promptPassword(ssid, sec);
    }

    private void promptPassword(String ssid, String sec) {
        EditText input = new EditText(this);
        input.setHint("Wi-Fi password");
        input.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        new AlertDialog.Builder(this)
                .setTitle("Connect to " + ssid)
                .setView(input)
                .setPositiveButton("Connect", (d, w) -> {
                    String pass = input.getText().toString();
                    input.setText("");
                    connectWifi(ssid, sec, pass);
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void connectWifi(String ssid, String sec, String pass) {
        String cmd = "WIFI_CONNECT " + sec + " " + encodeB64(ssid) +
                (pass.isEmpty() ? "" : (" " + encodeB64(pass)));
        Toast.makeText(this, "Connecting to " + ssid + "...", Toast.LENGTH_SHORT).show();
        runCtl(cmd, true);
    }
}
