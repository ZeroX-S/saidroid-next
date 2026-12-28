package com.android.location.provider;

/** Compile-only stub matching Android 13 /system/framework/com.android.location.provider.jar. */
public final class ProviderPropertiesUnbundled {
    private ProviderPropertiesUnbundled() {}

    public static ProviderPropertiesUnbundled create(
            boolean requiresNetwork,
            boolean requiresSatellite,
            boolean requiresCell,
            boolean hasMonetaryCost,
            boolean supportsAltitude,
            boolean supportsSpeed,
            boolean supportsBearing,
            int powerRequirement,
            int accuracy) {
        return new ProviderPropertiesUnbundled();
    }
}
