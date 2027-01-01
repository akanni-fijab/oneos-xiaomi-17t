package com.oneos.qstiles;

import android.content.ContentResolver;
import android.database.ContentObserver;
import android.graphics.drawable.Icon;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public final class WifiTileService extends TileService {
    private ContentObserver mObserver;

    private String getGlobal(String key, String def) {
        try {
            String v = Settings.Global.getString(getContentResolver(), key);
            return (v != null && !v.isEmpty()) ? v : def;
        } catch (Throwable t) {
            return def;
        }
    }

    private void refreshTile() {
        Tile tile = getQsTile();
        if (tile == null) return;
        String mode = getGlobal("oneos_net_mode", "guest");
        boolean avail = "1".equals(getGlobal("oneos_wifi_available", "1"));
        boolean on = "1".equals(getGlobal("oneos_wifi_enabled", "0"));
        boolean conn = "1".equals(getGlobal("oneos_wifi_connected", "0"));

        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_wifi));
        tile.setLabel("Wi-Fi");
        if ("native".equals(mode) && !avail) {
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle(on ? "Restores On" : "Host paused");
        } else if (conn) {
            tile.setState(Tile.STATE_ACTIVE);
            tile.setSubtitle("Connected");
        } else if (on) {
            tile.setState(Tile.STATE_ACTIVE);
            tile.setSubtitle("On");
        } else {
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle("Off");
        }
        tile.updateTile();
    }

    @Override
    public void onStartListening() {
        super.onStartListening();
        if (mObserver == null) {
            mObserver = new ContentObserver(new Handler(Looper.getMainLooper())) {
                @Override
                public void onChange(boolean selfChange) {
                    refreshTile();
                }
            };
            try {
                ContentResolver cr = getContentResolver();
                cr.registerContentObserver(Settings.Global.getUriFor("oneos_net_seq"), false, mObserver);
            } catch (Throwable ignored) {}
        }
        refreshTile();
    }

    @Override
    public void onStopListening() {
        if (mObserver != null) {
            try {
                getContentResolver().unregisterContentObserver(mObserver);
            } catch (Throwable ignored) {}
            mObserver = null;
        }
        super.onStopListening();
    }

    @Override
    public void onClick() {
        super.onClick();
        Tile tile = getQsTile();
        final boolean curOn = "1".equals(getGlobal("oneos_wifi_enabled", "0"));
        final String next = curOn ? "0" : "1";
        if (tile != null) {
            String mode = getGlobal("oneos_net_mode", "guest");
            if ("native".equals(mode)) {
                tile.setState(Tile.STATE_INACTIVE);
                tile.setSubtitle(!curOn ? "Restores On" : "Host paused");
            } else {
                tile.setState(!curOn ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
                tile.setSubtitle(!curOn ? "Turning on" : "Off");
            }
            tile.updateTile();
        }
        new Thread(() -> {
            String reply = OneosNetClient.send(getApplicationContext(), "SET_WIFI " + next);
            if (reply == null || !reply.startsWith("OK ")) {
                try {
                    Settings.Secure.putString(getContentResolver(), "oneos_net_cmd",
                            "wifi:" + next + ":" + System.currentTimeMillis());
                } catch (Throwable ignored) {}
            }
        }).start();
    }
}
