package org.saildroid.ime;

import android.app.Service;
import android.content.Intent;
import android.location.LocationManager;
import android.os.IBinder;

/** Official Android NetworkLocationProvider bound by LocationManagerService. */
public final class SailDroidNetworkLocationService extends Service {
    private SailDroidLocationProvider provider;

    @Override
    public IBinder onBind(Intent intent) {
        if (provider == null) {
            provider = new SailDroidLocationProvider(
                    this, "SailDroidNetworkLoc", LocationManager.NETWORK_PROVIDER, false);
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
