package com.android.location.provider;

import android.content.Context;
import android.location.Location;
import android.os.Bundle;
import android.os.IBinder;
import android.os.WorkSource;
import java.io.FileDescriptor;
import java.io.PrintWriter;
import java.util.List;

/** Compile-only stub matching Android 13 /system/framework/com.android.location.provider.jar. */
public abstract class LocationProviderBase {
    public interface OnFlushCompleteCallback {
        void onFlushComplete();
    }

    public LocationProviderBase(String tag, ProviderPropertiesUnbundled properties) {}
    public LocationProviderBase(Context context, String tag, ProviderPropertiesUnbundled properties) {}

    public IBinder getBinder() { return null; }
    public void setAllowed(boolean allowed) {}
    public void setEnabled(boolean enabled) {}
    public void setProperties(ProviderPropertiesUnbundled properties) {}
    public void reportLocation(Location location) {}
    public void reportLocations(List<Location> locations) {}
    protected void onInit() {}
    protected void onEnable() {}
    protected void onDisable() {}
    protected abstract void onSetRequest(ProviderRequestUnbundled request, WorkSource source);
    protected void onFlush(OnFlushCompleteCallback callback) { callback.onFlushComplete(); }
    protected boolean onSendExtraCommand(String command, Bundle extras) { return false; }
    protected void onDump(FileDescriptor fd, PrintWriter pw, String[] args) {}
}
