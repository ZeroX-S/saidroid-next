package org.saildroid.ime;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;

/** Official Android FusedLocationProvider bound by LocationManagerService. */
public final class SailDroidFusedLocationService extends Service {
    private SailDroidLocationProvider provider;

    @Override
    public IBinder onBind(Intent intent) {
        if (provider == null) {
            provider = new SailDroidLocationProvider(
                    this, "SailDroidFusedLoc", "fused", true);
        }
        return provider.getBinder();
    }

    @Override
    public void onDestroy() {
        if (provider != null) {
            provider.shutdown();
            provider = null;
        }
        super.onDestroy();
    }
}
