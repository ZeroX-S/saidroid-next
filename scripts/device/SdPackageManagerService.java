import android.content.*;
import android.content.pm.*;
import android.os.*;
import android.os.Process;
import java.lang.reflect.*;
import java.util.*;

/** API 28 package service. Answers derive from the real selected APK. */
public final class SdPackageManagerService implements InvocationHandler {
    private static final String DESCRIPTOR = "android.content.pm.IPackageManager";
    private static final boolean USE_BINDER_PROXY = hasKernelBinderDriver();

    static boolean hasKernelBinderDriver() {
        if (!"Dalvik".equalsIgnoreCase(System.getProperty("java.vm.name"))) {
            return false;
        }
        String[] candidates = {"/dev/binder", "/home/art/runtime/binder/binder"};
        for (String path : candidates) {
            try {
                android.system.StructStat st = android.system.Os.stat(path);
                if (st != null && android.system.OsConstants.S_ISCHR(st.st_mode)
                        && android.system.Os.access(path,
                                android.system.OsConstants.R_OK | android.system.OsConstants.W_OK)) {
                    return true;
                }
            } catch (Throwable ignored) {
            }
        }
        return false;
    }
    private static final Method[] STUB_METHODS = new Method[194];
    static {
        try {
            Class<?> c = android.content.pm.IPackageManager.class;
            STUB_METHODS[0] = c.getMethod("checkPackageStartable", java.lang.String.class, int.class);
            STUB_METHODS[1] = c.getMethod("isPackageAvailable", java.lang.String.class, int.class);
            STUB_METHODS[2] = c.getMethod("getPackageInfo", java.lang.String.class, int.class, int.class);
            STUB_METHODS[3] = c.getMethod("getPackageInfoVersioned", android.content.pm.VersionedPackage.class, int.class, int.class);
            STUB_METHODS[4] = c.getMethod("getPackageUid", java.lang.String.class, int.class, int.class);
            STUB_METHODS[5] = c.getMethod("getPackageGids", java.lang.String.class, int.class, int.class);
            STUB_METHODS[6] = c.getMethod("currentToCanonicalPackageNames", java.lang.String[].class);
            STUB_METHODS[7] = c.getMethod("canonicalToCurrentPackageNames", java.lang.String[].class);
            STUB_METHODS[8] = c.getMethod("getPermissionInfo", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[9] = c.getMethod("queryPermissionsByGroup", java.lang.String.class, int.class);
            STUB_METHODS[10] = c.getMethod("getPermissionGroupInfo", java.lang.String.class, int.class);
            STUB_METHODS[11] = c.getMethod("getAllPermissionGroups", int.class);
            STUB_METHODS[12] = c.getMethod("getApplicationInfo", java.lang.String.class, int.class, int.class);
            STUB_METHODS[13] = c.getMethod("getActivityInfo", android.content.ComponentName.class, int.class, int.class);
            STUB_METHODS[14] = c.getMethod("activitySupportsIntent", android.content.ComponentName.class, android.content.Intent.class, java.lang.String.class);
            STUB_METHODS[15] = c.getMethod("getReceiverInfo", android.content.ComponentName.class, int.class, int.class);
            STUB_METHODS[16] = c.getMethod("getServiceInfo", android.content.ComponentName.class, int.class, int.class);
            STUB_METHODS[17] = c.getMethod("getProviderInfo", android.content.ComponentName.class, int.class, int.class);
            STUB_METHODS[18] = c.getMethod("checkPermission", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[19] = c.getMethod("checkUidPermission", java.lang.String.class, int.class);
            STUB_METHODS[20] = c.getMethod("addPermission", android.content.pm.PermissionInfo.class);
            STUB_METHODS[21] = c.getMethod("removePermission", java.lang.String.class);
            STUB_METHODS[22] = c.getMethod("grantRuntimePermission", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[23] = c.getMethod("revokeRuntimePermission", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[24] = c.getMethod("resetRuntimePermissions");
            STUB_METHODS[25] = c.getMethod("getPermissionFlags", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[26] = c.getMethod("updatePermissionFlags", java.lang.String.class, java.lang.String.class, int.class, int.class, int.class);
            STUB_METHODS[27] = c.getMethod("updatePermissionFlagsForAllApps", int.class, int.class, int.class);
            STUB_METHODS[28] = c.getMethod("shouldShowRequestPermissionRationale", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[29] = c.getMethod("isProtectedBroadcast", java.lang.String.class);
            STUB_METHODS[30] = c.getMethod("checkSignatures", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[31] = c.getMethod("checkUidSignatures", int.class, int.class);
            STUB_METHODS[32] = c.getMethod("getAllPackages");
            STUB_METHODS[33] = c.getMethod("getPackagesForUid", int.class);
            STUB_METHODS[34] = c.getMethod("getNameForUid", int.class);
            STUB_METHODS[35] = c.getMethod("getNamesForUids", int[].class);
            STUB_METHODS[36] = c.getMethod("getUidForSharedUser", java.lang.String.class);
            STUB_METHODS[37] = c.getMethod("getFlagsForUid", int.class);
            STUB_METHODS[38] = c.getMethod("getPrivateFlagsForUid", int.class);
            STUB_METHODS[39] = c.getMethod("isUidPrivileged", int.class);
            STUB_METHODS[40] = c.getMethod("getAppOpPermissionPackages", java.lang.String.class);
            STUB_METHODS[41] = c.getMethod("resolveIntent", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[42] = c.getMethod("findPersistentPreferredActivity", android.content.Intent.class, int.class);
            STUB_METHODS[43] = c.getMethod("canForwardTo", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[44] = c.getMethod("queryIntentActivities", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[45] = c.getMethod("queryIntentActivityOptions", android.content.ComponentName.class, android.content.Intent[].class, java.lang.String[].class, android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[46] = c.getMethod("queryIntentReceivers", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[47] = c.getMethod("resolveService", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[48] = c.getMethod("queryIntentServices", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[49] = c.getMethod("queryIntentContentProviders", android.content.Intent.class, java.lang.String.class, int.class, int.class);
            STUB_METHODS[50] = c.getMethod("getInstalledPackages", int.class, int.class);
            STUB_METHODS[51] = c.getMethod("getPackagesHoldingPermissions", java.lang.String[].class, int.class, int.class);
            STUB_METHODS[52] = c.getMethod("getInstalledApplications", int.class, int.class);
            STUB_METHODS[53] = c.getMethod("getPersistentApplications", int.class);
            STUB_METHODS[54] = c.getMethod("resolveContentProvider", java.lang.String.class, int.class, int.class);
            STUB_METHODS[55] = c.getMethod("querySyncProviders", java.util.List.class, java.util.List.class);
            STUB_METHODS[56] = c.getMethod("queryContentProviders", java.lang.String.class, int.class, int.class, java.lang.String.class);
            STUB_METHODS[57] = c.getMethod("getInstrumentationInfo", android.content.ComponentName.class, int.class);
            STUB_METHODS[58] = c.getMethod("queryInstrumentation", java.lang.String.class, int.class);
            STUB_METHODS[59] = c.getMethod("finishPackageInstall", int.class, boolean.class);
            STUB_METHODS[60] = c.getMethod("setInstallerPackageName", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[61] = c.getMethod("setApplicationCategoryHint", java.lang.String.class, int.class, java.lang.String.class);
            STUB_METHODS[62] = c.getMethod("deletePackageAsUser", java.lang.String.class, int.class, android.content.pm.IPackageDeleteObserver.class, int.class, int.class);
            STUB_METHODS[63] = c.getMethod("deletePackageVersioned", android.content.pm.VersionedPackage.class, android.content.pm.IPackageDeleteObserver2.class, int.class, int.class);
            STUB_METHODS[64] = c.getMethod("getInstallerPackageName", java.lang.String.class);
            STUB_METHODS[65] = c.getMethod("resetApplicationPreferences", int.class);
            STUB_METHODS[66] = c.getMethod("getLastChosenActivity", android.content.Intent.class, java.lang.String.class, int.class);
            STUB_METHODS[67] = c.getMethod("setLastChosenActivity", android.content.Intent.class, java.lang.String.class, int.class, android.content.IntentFilter.class, int.class, android.content.ComponentName.class);
            STUB_METHODS[68] = c.getMethod("addPreferredActivity", android.content.IntentFilter.class, int.class, android.content.ComponentName[].class, android.content.ComponentName.class, int.class);
            STUB_METHODS[69] = c.getMethod("replacePreferredActivity", android.content.IntentFilter.class, int.class, android.content.ComponentName[].class, android.content.ComponentName.class, int.class);
            STUB_METHODS[70] = c.getMethod("clearPackagePreferredActivities", java.lang.String.class);
            STUB_METHODS[71] = c.getMethod("getPreferredActivities", java.util.List.class, java.util.List.class, java.lang.String.class);
            STUB_METHODS[72] = c.getMethod("addPersistentPreferredActivity", android.content.IntentFilter.class, android.content.ComponentName.class, int.class);
            STUB_METHODS[73] = c.getMethod("clearPackagePersistentPreferredActivities", java.lang.String.class, int.class);
            STUB_METHODS[74] = c.getMethod("addCrossProfileIntentFilter", android.content.IntentFilter.class, java.lang.String.class, int.class, int.class, int.class);
            STUB_METHODS[75] = c.getMethod("clearCrossProfileIntentFilters", int.class, java.lang.String.class);
            STUB_METHODS[76] = c.getMethod("setPackagesSuspendedAsUser", java.lang.String[].class, boolean.class, android.os.PersistableBundle.class, android.os.PersistableBundle.class, java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[77] = c.getMethod("isPackageSuspendedForUser", java.lang.String.class, int.class);
            STUB_METHODS[78] = c.getMethod("getSuspendedPackageAppExtras", java.lang.String.class, int.class);
            STUB_METHODS[79] = c.getMethod("getPreferredActivityBackup", int.class);
            STUB_METHODS[80] = c.getMethod("restorePreferredActivities", byte[].class, int.class);
            STUB_METHODS[81] = c.getMethod("getDefaultAppsBackup", int.class);
            STUB_METHODS[82] = c.getMethod("restoreDefaultApps", byte[].class, int.class);
            STUB_METHODS[83] = c.getMethod("getIntentFilterVerificationBackup", int.class);
            STUB_METHODS[84] = c.getMethod("restoreIntentFilterVerification", byte[].class, int.class);
            STUB_METHODS[85] = c.getMethod("getPermissionGrantBackup", int.class);
            STUB_METHODS[86] = c.getMethod("restorePermissionGrants", byte[].class, int.class);
            STUB_METHODS[87] = c.getMethod("getHomeActivities", java.util.List.class);
            STUB_METHODS[88] = c.getMethod("setHomeActivity", android.content.ComponentName.class, int.class);
            STUB_METHODS[89] = c.getMethod("setComponentEnabledSetting", android.content.ComponentName.class, int.class, int.class, int.class);
            STUB_METHODS[90] = c.getMethod("getComponentEnabledSetting", android.content.ComponentName.class, int.class);
            STUB_METHODS[91] = c.getMethod("setApplicationEnabledSetting", java.lang.String.class, int.class, int.class, int.class, java.lang.String.class);
            STUB_METHODS[92] = c.getMethod("getApplicationEnabledSetting", java.lang.String.class, int.class);
            STUB_METHODS[93] = c.getMethod("logAppProcessStartIfNeeded", java.lang.String.class, int.class, java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[94] = c.getMethod("flushPackageRestrictionsAsUser", int.class);
            STUB_METHODS[95] = c.getMethod("setPackageStoppedState", java.lang.String.class, boolean.class, int.class);
            STUB_METHODS[96] = c.getMethod("freeStorageAndNotify", java.lang.String.class, long.class, int.class, android.content.pm.IPackageDataObserver.class);
            STUB_METHODS[97] = c.getMethod("freeStorage", java.lang.String.class, long.class, int.class, android.content.IntentSender.class);
            STUB_METHODS[98] = c.getMethod("deleteApplicationCacheFiles", java.lang.String.class, android.content.pm.IPackageDataObserver.class);
            STUB_METHODS[99] = c.getMethod("deleteApplicationCacheFilesAsUser", java.lang.String.class, int.class, android.content.pm.IPackageDataObserver.class);
            STUB_METHODS[100] = c.getMethod("clearApplicationUserData", java.lang.String.class, android.content.pm.IPackageDataObserver.class, int.class);
            STUB_METHODS[101] = c.getMethod("clearApplicationProfileData", java.lang.String.class);
            STUB_METHODS[102] = c.getMethod("getPackageSizeInfo", java.lang.String.class, int.class, android.content.pm.IPackageStatsObserver.class);
            STUB_METHODS[103] = c.getMethod("getSystemSharedLibraryNames");
            STUB_METHODS[104] = c.getMethod("getSystemAvailableFeatures");
            STUB_METHODS[105] = c.getMethod("hasSystemFeature", java.lang.String.class, int.class);
            STUB_METHODS[106] = c.getMethod("enterSafeMode");
            STUB_METHODS[107] = c.getMethod("isSafeMode");
            STUB_METHODS[108] = c.getMethod("systemReady");
            STUB_METHODS[109] = c.getMethod("hasSystemUidErrors");
            STUB_METHODS[110] = c.getMethod("performFstrimIfNeeded");
            STUB_METHODS[111] = c.getMethod("updatePackagesIfNeeded");
            STUB_METHODS[112] = c.getMethod("notifyPackageUse", java.lang.String.class, int.class);
            STUB_METHODS[113] = c.getMethod("notifyDexLoad", java.lang.String.class, java.util.List.class, java.util.List.class, java.lang.String.class);
            STUB_METHODS[114] = c.getMethod("registerDexModule", java.lang.String.class, java.lang.String.class, boolean.class, android.content.pm.IDexModuleRegisterCallback.class);
            STUB_METHODS[115] = c.getMethod("performDexOptMode", java.lang.String.class, boolean.class, java.lang.String.class, boolean.class, boolean.class, java.lang.String.class);
            STUB_METHODS[116] = c.getMethod("performDexOptSecondary", java.lang.String.class, java.lang.String.class, boolean.class);
            STUB_METHODS[117] = c.getMethod("dumpProfiles", java.lang.String.class);
            STUB_METHODS[118] = c.getMethod("forceDexOpt", java.lang.String.class);
            STUB_METHODS[119] = c.getMethod("runBackgroundDexoptJob", java.util.List.class);
            STUB_METHODS[120] = c.getMethod("reconcileSecondaryDexFiles", java.lang.String.class);
            STUB_METHODS[121] = c.getMethod("nextPackageToClean", android.content.pm.PackageCleanItem.class);
            STUB_METHODS[122] = c.getMethod("getMoveStatus", int.class);
            STUB_METHODS[123] = c.getMethod("registerMoveCallback", android.content.pm.IPackageMoveObserver.class);
            STUB_METHODS[124] = c.getMethod("unregisterMoveCallback", android.content.pm.IPackageMoveObserver.class);
            STUB_METHODS[125] = c.getMethod("movePackage", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[126] = c.getMethod("movePrimaryStorage", java.lang.String.class);
            STUB_METHODS[127] = c.getMethod("addPermissionAsync", android.content.pm.PermissionInfo.class);
            STUB_METHODS[128] = c.getMethod("setInstallLocation", int.class);
            STUB_METHODS[129] = c.getMethod("getInstallLocation");
            STUB_METHODS[130] = c.getMethod("installExistingPackageAsUser", java.lang.String.class, int.class, int.class, int.class);
            STUB_METHODS[131] = c.getMethod("verifyPendingInstall", int.class, int.class);
            STUB_METHODS[132] = c.getMethod("extendVerificationTimeout", int.class, int.class, long.class);
            STUB_METHODS[133] = c.getMethod("verifyIntentFilter", int.class, int.class, java.util.List.class);
            STUB_METHODS[134] = c.getMethod("getIntentVerificationStatus", java.lang.String.class, int.class);
            STUB_METHODS[135] = c.getMethod("updateIntentVerificationStatus", java.lang.String.class, int.class, int.class);
            STUB_METHODS[136] = c.getMethod("getIntentFilterVerifications", java.lang.String.class);
            STUB_METHODS[137] = c.getMethod("getAllIntentFilters", java.lang.String.class);
            STUB_METHODS[138] = c.getMethod("setDefaultBrowserPackageName", java.lang.String.class, int.class);
            STUB_METHODS[139] = c.getMethod("getDefaultBrowserPackageName", int.class);
            STUB_METHODS[140] = c.getMethod("getVerifierDeviceIdentity");
            STUB_METHODS[141] = c.getMethod("isFirstBoot");
            STUB_METHODS[142] = c.getMethod("isOnlyCoreApps");
            STUB_METHODS[143] = c.getMethod("isUpgrade");
            STUB_METHODS[144] = c.getMethod("setPermissionEnforced", java.lang.String.class, boolean.class);
            STUB_METHODS[145] = c.getMethod("isPermissionEnforced", java.lang.String.class);
            STUB_METHODS[146] = c.getMethod("isStorageLow");
            STUB_METHODS[147] = c.getMethod("setApplicationHiddenSettingAsUser", java.lang.String.class, boolean.class, int.class);
            STUB_METHODS[148] = c.getMethod("getApplicationHiddenSettingAsUser", java.lang.String.class, int.class);
            STUB_METHODS[149] = c.getMethod("setSystemAppHiddenUntilInstalled", java.lang.String.class, boolean.class);
            STUB_METHODS[150] = c.getMethod("setSystemAppInstallState", java.lang.String.class, boolean.class, int.class);
            STUB_METHODS[151] = c.getMethod("getPackageInstaller");
            STUB_METHODS[152] = c.getMethod("setBlockUninstallForUser", java.lang.String.class, boolean.class, int.class);
            STUB_METHODS[153] = c.getMethod("getBlockUninstallForUser", java.lang.String.class, int.class);
            STUB_METHODS[154] = c.getMethod("getKeySetByAlias", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[155] = c.getMethod("getSigningKeySet", java.lang.String.class);
            STUB_METHODS[156] = c.getMethod("isPackageSignedByKeySet", java.lang.String.class, android.content.pm.KeySet.class);
            STUB_METHODS[157] = c.getMethod("isPackageSignedByKeySetExactly", java.lang.String.class, android.content.pm.KeySet.class);
            STUB_METHODS[158] = c.getMethod("addOnPermissionsChangeListener", android.content.pm.IOnPermissionsChangeListener.class);
            STUB_METHODS[159] = c.getMethod("removeOnPermissionsChangeListener", android.content.pm.IOnPermissionsChangeListener.class);
            STUB_METHODS[160] = c.getMethod("grantDefaultPermissionsToEnabledCarrierApps", java.lang.String[].class, int.class);
            STUB_METHODS[161] = c.getMethod("grantDefaultPermissionsToEnabledImsServices", java.lang.String[].class, int.class);
            STUB_METHODS[162] = c.getMethod("grantDefaultPermissionsToEnabledTelephonyDataServices", java.lang.String[].class, int.class);
            STUB_METHODS[163] = c.getMethod("revokeDefaultPermissionsFromDisabledTelephonyDataServices", java.lang.String[].class, int.class);
            STUB_METHODS[164] = c.getMethod("grantDefaultPermissionsToActiveLuiApp", java.lang.String.class, int.class);
            STUB_METHODS[165] = c.getMethod("revokeDefaultPermissionsFromLuiApps", java.lang.String[].class, int.class);
            STUB_METHODS[166] = c.getMethod("isPermissionRevokedByPolicy", java.lang.String.class, java.lang.String.class, int.class);
            STUB_METHODS[167] = c.getMethod("getPermissionControllerPackageName");
            STUB_METHODS[168] = c.getMethod("getInstantApps", int.class);
            STUB_METHODS[169] = c.getMethod("getInstantAppCookie", java.lang.String.class, int.class);
            STUB_METHODS[170] = c.getMethod("setInstantAppCookie", java.lang.String.class, byte[].class, int.class);
            STUB_METHODS[171] = c.getMethod("getInstantAppIcon", java.lang.String.class, int.class);
            STUB_METHODS[172] = c.getMethod("isInstantApp", java.lang.String.class, int.class);
            STUB_METHODS[173] = c.getMethod("setRequiredForSystemUser", java.lang.String.class, boolean.class);
            STUB_METHODS[174] = c.getMethod("setUpdateAvailable", java.lang.String.class, boolean.class);
            STUB_METHODS[175] = c.getMethod("getServicesSystemSharedLibraryPackageName");
            STUB_METHODS[176] = c.getMethod("getSharedSystemSharedLibraryPackageName");
            STUB_METHODS[177] = c.getMethod("getChangedPackages", int.class, int.class);
            STUB_METHODS[178] = c.getMethod("isPackageDeviceAdminOnAnyUser", java.lang.String.class);
            STUB_METHODS[179] = c.getMethod("getInstallReason", java.lang.String.class, int.class);
            STUB_METHODS[180] = c.getMethod("getSharedLibraries", java.lang.String.class, int.class, int.class);
            STUB_METHODS[181] = c.getMethod("canRequestPackageInstalls", java.lang.String.class, int.class);
            STUB_METHODS[182] = c.getMethod("deletePreloadsFileCache");
            STUB_METHODS[183] = c.getMethod("getInstantAppResolverComponent");
            STUB_METHODS[184] = c.getMethod("getInstantAppResolverSettingsComponent");
            STUB_METHODS[185] = c.getMethod("getInstantAppInstallerComponent");
            STUB_METHODS[186] = c.getMethod("getInstantAppAndroidId", java.lang.String.class, int.class);
            STUB_METHODS[187] = c.getMethod("getArtManager");
            STUB_METHODS[188] = c.getMethod("setHarmfulAppWarning", java.lang.String.class, java.lang.CharSequence.class, int.class);
            STUB_METHODS[189] = c.getMethod("getHarmfulAppWarning", java.lang.String.class, int.class);
            STUB_METHODS[190] = c.getMethod("hasSigningCertificate", java.lang.String.class, byte[].class, int.class);
            STUB_METHODS[191] = c.getMethod("hasUidSigningCertificate", int.class, byte[].class, int.class);
            STUB_METHODS[192] = c.getMethod("getSystemTextClassifierPackageName");
            STUB_METHODS[193] = c.getMethod("isPackageStateProtected", java.lang.String.class, int.class);
        } catch (NoSuchMethodException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    private static final SdPackageManagerService instance=new SdPackageManagerService();
    private final PackageManagerStub stub;
    private final Binder binder;
    private final IPackageManager service;
    private SdAppPermissions permissions;
    private final HashMap<Integer,Long> useTimes=new HashMap<Integer,Long>();
    private final LinkedHashSet<String> loadedDex=new LinkedHashSet<String>();
    private SdPackageManagerService(){
        this.stub = new PackageManagerStub();
        this.binder = new Binder() {
            @Override
            public String getInterfaceDescriptor() {
                return DESCRIPTOR;
            }

            @Override
            public IInterface queryLocalInterface(String descriptor) {
                if (USE_BINDER_PROXY) {
                    return null;
                }
                return DESCRIPTOR.equals(descriptor) ? stub : null;
            }

            @Override
            protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws RemoteException {
                try {
                    return stub.onTransact(code, data, reply, flags);
                } catch (SecurityException
                        | BadParcelableException
                        | IllegalArgumentException
                        | NullPointerException
                        | IllegalStateException
                        | NetworkOnMainThreadException
                        | UnsupportedOperationException
                        | ServiceSpecificException e) {
                    if (reply != null && (flags & IBinder.FLAG_ONEWAY) == 0) {
                        reply.setDataPosition(0);
                        reply.setDataSize(0);
                        reply.writeException(e);
                        return true;
                    }
                    throw e;
                }
            }
        };
        if (!USE_BINDER_PROXY) {
            this.binder.attachInterface(this.stub, DESCRIPTOR);
        }
        this.service = IPackageManager.Stub.asInterface(this.binder);
    }
    public static IBinder binder(){return instance.binder;}public static IPackageManager service(){return instance.service;}

    private static final Signature[] PLATFORM_SIGNATURES = new Signature[]{
            new Signature("3082035e30820246020900a4766b6be9916829300d06092a864886f70d01010b"
                    + "05003070310b30090603550406130255533113301106035504080c0a43616c69"
                    + "666f726e69613116301406035504070c0d4d6f756e7461696e20566965773110"
                    + "300e060355040a0c07416e64726f69643110300e060355040b0c07416e64726f"
                    + "69643110300e06035504030c07416e64726f69643020170d3236313232363134"
                    + "313031345a180f32303534303531333134313031345a3070310b300906035504"
                    + "06130255533113301106035504080c0a43616c69666f726e6961311630140603"
                    + "5504070c0d4d6f756e7461696e20566965773110300e060355040a0c07416e64"
                    + "726f69643110300e060355040b0c07416e64726f69643110300e06035504030c"
                    + "07416e64726f696430820122300d06092a864886f70d01010105000382010f00"
                    + "3082010a0282010100b3a3d917dbc501e819cb536137b2c3e698cab59dcb6162"
                    + "dabea9fd619b2dcb65d25eb96914bf9fab2c078e38afe141b6c61bb6b41bf0aa"
                    + "4d10c2cade2be39987ba747f36f2c5f6537dfd02a6f93d08b1913ebc16dc8219"
                    + "345a96222d6f4448109d72da9be2859bc0a000d7fc17592e87e4348c3dae9fa8"
                    + "242f88f5b545da0b7a0a80d3844eec92265fb721169f6b28504e0a14c82c2002"
                    + "78d5934bfe05169ecc463febae346643f2887116d25f6617c627a62e3c8ac68f"
                    + "8ddbcaf3512916e9b0dd4d7738b3d677220507a99d238d90181f46c582d96c92"
                    + "ef7dba582a6ba293b20fdaf49486af4289c12216d04fa592c5c01b7e75e74902"
                    + "d2781b6aea589f068f0203010001300d06092a864886f70d01010b0500038201"
                    + "010009346805743629c17a7b3aaff7de686a585c340ab0830203d6ff0b2f0c26"
                    + "bbaa674432b33dd88724c98e2d503b1eff5b7c7753c35d62af8d1a37aef08308"
                    + "631858dbd12c9f32c8d8768efc933750b00ff81267574801eec4fde50a51f624"
                    + "05d83da6e8016d5621cd28ecb91b8fb6fd5835f31e315a8ec0ef1052ff38859e"
                    + "9573a26e712847d86f27c77e40ad75737d95b1bd73199a687266d596b0a1b37b"
                    + "7a001e77256f3a0151cea69b8476b7cd6ec7226938350ce0c57c9ff532ad5ddc"
                    + "8e34f031b1aa8d02c68af0d5e66dc2f11755bf5a8c2a649972c627131d921b1d"
                    + "acae32307dbae523b2c1822561afb5068f717e3d8b36a1a31cc56a23440909c4"
                    + "15d1")
    };

    public static Signature[] platformSignatures() {
        return PLATFORM_SIGNATURES.clone();
    }

    public static String platformFrameworkApkPath() {
        String root = System.getenv("ANDROID_ROOT");
        java.io.File sysApk = new java.io.File("/system/framework/framework-res.apk");
        if (root == null || root.isEmpty()) return sysApk.getPath();
        java.io.File rootApk = new java.io.File(root, "framework/framework-res.apk");
        if (sysApk.isFile() && rootApk.isFile() && sysApk.length() == rootApk.length()) {
            return sysApk.getPath();
        }
        return root + "/framework/framework-res.apk";
    }

    private static SigningInfo buildSigningInfo(Signature[] sigs) {
        if (sigs == null || sigs.length == 0) return null;
        try {
            return new SigningInfo(new PackageParser.SigningDetails(sigs, 2));
        } catch (Throwable ignored) {
            return new SigningInfo(new PackageParser.SigningDetails(
                    sigs, 2, new android.util.ArraySet<java.security.PublicKey>(), null, null));
        }
    }

    private static boolean validCrossPackageName(String name){
        return name!=null&&name.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+")&&!name.equals("android");
    }

    private static final class CrossAppEntry {
        final long recordMtime;
        final String packageName;
        final String label;
        final String versionName;
        final int versionCode;
        final String apkPath;
        final String nativePath;
        final String dataPath;
        final boolean debuggable;
        final int baseTargetSdk;
        final Signature[] signatures;
        final String[] requestedPermissions;
        final String[] splitNames;
        final String[] splitApks;
        final String fakeSignature;
        final long installTime;
        volatile boolean apkMetaParsed;
        volatile Bundle appMetaData;
        volatile String className;
        volatile int parsedTargetSdk;
        volatile boolean apkSigningParsed;
        volatile PackageParser.SigningDetails signingDetails;

        CrossAppEntry(long recordMtime, String packageName, String label, String versionName,
                      int versionCode, String apkPath, String nativePath, String dataPath,
                      boolean debuggable, int baseTargetSdk, Signature[] signatures,
                      String[] requestedPermissions, String[] splitNames, String[] splitApks,
                      String fakeSignature, long installTime) {
            this.recordMtime = recordMtime;
            this.packageName = packageName;
            this.label = label;
            this.versionName = versionName;
            this.versionCode = versionCode;
            this.apkPath = apkPath;
            this.nativePath = nativePath;
            this.dataPath = dataPath;
            this.debuggable = debuggable;
            this.baseTargetSdk = baseTargetSdk;
            this.signatures = signatures;
            this.requestedPermissions = requestedPermissions;
            this.splitNames = (splitNames != null && splitNames.length > 0) ? splitNames : null;
            this.splitApks = (splitApks != null && splitApks.length > 0) ? splitApks : null;
            this.fakeSignature = fakeSignature != null ? fakeSignature : "";
            this.installTime = installTime > 0L ? installTime : System.currentTimeMillis();
            this.parsedTargetSdk = baseTargetSdk;
        }
    }

    private static final java.util.concurrent.ConcurrentHashMap<String, CrossAppEntry> crossCache =
            new java.util.concurrent.ConcurrentHashMap<String, CrossAppEntry>();

    public static void invalidateCrossAppCache(String packageName) {
        if (packageName == null || packageName.isEmpty()) {
            crossCache.clear();
        } else {
            crossCache.remove(packageName);
        }
        SdIntentRegistry.invalidateCache();
        SdPackageCommand.refreshIfBound();
    }

    private static Signature[] decodeCertificates(org.json.JSONArray arr) {
        if (arr == null || arr.length() == 0) return null;
        ArrayList<Signature> list = new ArrayList<Signature>(arr.length());
        for (int i = 0; i < arr.length(); i++) {
            String b64 = arr.optString(i, null);
            if (b64 == null || b64.isEmpty()) continue;
            try {
                byte[] der = android.util.Base64.decode(b64, android.util.Base64.DEFAULT);
                if (der != null && der.length > 0) list.add(new Signature(der));
            } catch (Throwable ignored) {
            }
        }
        return list.isEmpty() ? null : list.toArray(new Signature[list.size()]);
    }

    private static String[] decodeStringArray(org.json.JSONArray arr) {
        if (arr == null) return new String[0];
        ArrayList<String> list = new ArrayList<String>(arr.length());
        for (int i = 0; i < arr.length(); i++) {
            String s = arr.optString(i, null);
            if (s != null && !s.isEmpty()) list.add(s);
        }
        return list.toArray(new String[list.size()]);
    }

    private static CrossAppEntry loadCrossAppEntry(String name) {
        if (!validCrossPackageName(name) || SdApkPackage.NAME.equals(name)) return null;
        try {
            java.io.File appsDir = appsDirectory();
            java.io.File recFile = new java.io.File(new java.io.File(appsDir, name), "record.json");
            long mtime = -1L;
            boolean hasRecFile = false;
            try {
                hasRecFile = recFile.isFile();
                if (hasRecFile) mtime = recFile.lastModified();
            } catch (Throwable ignored) {
                hasRecFile = false;
            }
            CrossAppEntry existing = crossCache.get(name);
            if (existing != null && existing.recordMtime == mtime && mtime >= 0L) {
                return existing;
            }
            org.json.JSONObject rec = null;
            if (hasRecFile) {
                try {
                    String raw = new String(java.nio.file.Files.readAllBytes(recFile.toPath()), "UTF-8");
                    org.json.JSONObject parsed = new org.json.JSONObject(raw);
                    if (name.equals(parsed.optString("package"))) rec = parsed;
                } catch (Throwable ignored) {
                }
            }
            org.json.JSONObject snap = SdIntentRegistry.packageSnapshot(name);
            String snapFakeSig = snap != null ? snap.optString("fakeSignature", "") : "";
            long snapInstallTime = snap != null ? snap.optLong("firstInstallTime", snap.optLong("mtime", 0L)) : 0L;
            if (rec == null) {
                if (snap == null) return null;
                CrossAppEntry fromSnap = new CrossAppEntry(
                        snap.optLong("mtime", 0L),
                        name,
                        snap.optString("label", name),
                        snap.optString("versionName", ""),
                        snap.optInt("versionCode", 1),
                        snap.optString("apk", null),
                        null,
                        "/home/art/apps/" + name + "/data",
                        false,
                        snap.optInt("targetSdk", 28),
                        decodeCertificates(snap.optJSONArray("certificates")),
                        new String[0], decodeStringArray(snap.optJSONArray("splitNames")),
                        decodeStringArray(snap.optJSONArray("splitApks")),
                        snapFakeSig, snapInstallTime);
                crossCache.put(name, fromSnap);
                return fromSnap;
            }
            long installTs = mtime > 0L ? mtime : snapInstallTime;
            CrossAppEntry loaded = new CrossAppEntry(
                    mtime,
                    name,
                    rec.optString("label", name),
                    rec.optString("versionName", ""),
                    rec.optInt("versionCode", 1),
                    rec.optString("apk", null),
                    rec.optString("native", null),
                    rec.optString("data", "/home/art/apps/" + name + "/data"),
                    rec.optBoolean("debuggable", false),
                    rec.optInt("targetSdk", 28),
                    decodeCertificates(rec.optJSONArray("certificates")),
                    decodeStringArray(rec.optJSONArray("requestedPermissions")),
                    decodeStringArray(rec.optJSONArray("splitNames")),
                    decodeStringArray(rec.optJSONArray("splitApks")),
                    snapFakeSig, installTs);
            crossCache.put(name, loaded);
            return loaded;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static void ensureCrossApkMetaData(CrossAppEntry entry) {
        if (entry == null || entry.apkMetaParsed) return;
        synchronized (entry) {
            if (entry.apkMetaParsed) return;
            try {
                if (entry.apkPath != null && !entry.apkPath.isEmpty()) {
                    java.io.File apkFile = new java.io.File(entry.apkPath);
                    if (apkFile.isFile()) {
                        PackageParser.Package pkg = new PackageParser().parsePackage(apkFile, 0);
                        if (pkg != null && entry.packageName.equals(pkg.packageName)) {
                            entry.appMetaData = pkg.mAppMetaData;
                            if (pkg.applicationInfo != null) {
                                entry.className = pkg.applicationInfo.className;
                                if (pkg.applicationInfo.targetSdkVersion > 0) {
                                    entry.parsedTargetSdk = pkg.applicationInfo.targetSdkVersion;
                                }
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                entry.apkMetaParsed = true;
            }
        }
    }

    private static void ensureCrossApkSigningDetails(CrossAppEntry entry) {
        if (entry == null || entry.apkSigningParsed) return;
        synchronized (entry) {
            if (entry.apkSigningParsed) return;
            try {
                if (entry.apkPath != null && !entry.apkPath.isEmpty()) {
                    java.io.File apkFile = new java.io.File(entry.apkPath);
                    if (apkFile.isFile()) {
                        PackageParser.Package pkg = new PackageParser().parsePackage(apkFile, 0);
                        if (pkg != null && entry.packageName.equals(pkg.packageName)) {
                            PackageParser.collectCertificates(pkg, false);
                            if (pkg.mSigningDetails != null
                                    && pkg.mSigningDetails != PackageParser.SigningDetails.UNKNOWN) {
                                entry.signingDetails = pkg.mSigningDetails;
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                entry.apkSigningParsed = true;
            }
        }
    }

    private static boolean isRemoteOrBrokerCall() {
        if (SdApkPackage.NAME.isEmpty()) return true;
        try {
            int callerPid = Binder.getCallingPid();
            return callerPid > 0 && callerPid != Process.myPid();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String remoteCallerPackage() {
        try {
            int callerPid = Binder.getCallingPid();
            if (callerPid > 0 && callerPid != Process.myPid()) {
                return SdCallerIdentity.packageForPid(callerPid);
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static ApplicationInfo buildCrossApplicationInfo(CrossAppEntry entry, int flags) {
        if (entry == null) return null;
        if ((flags & PackageManager.GET_META_DATA) != 0) {
            ensureCrossApkMetaData(entry);
        }
        ApplicationInfo ai = new ApplicationInfo();
        ai.packageName = entry.packageName;
        ai.processName = entry.packageName;
        ai.uid = Process.myUid();
        ai.enabled = true;
        ai.flags = ApplicationInfo.FLAG_INSTALLED
                | (entry.debuggable ? ApplicationInfo.FLAG_DEBUGGABLE : 0)
                | SdGmsPolicy.extraAppFlags(entry.packageName);
        ai.targetSdkVersion = entry.parsedTargetSdk > 0 ? entry.parsedTargetSdk : 28;
        ai.nonLocalizedLabel = entry.label;
        ai.className = entry.className != null ? entry.className : "android.app.Application";
        String selfData = System.getProperty("saidroid.data", "");
        boolean brokerOrRemote = isRemoteOrBrokerCall();
        boolean guestAppView = brokerOrRemote
                || (SdApkPackage.APK != null && SdApkPackage.APK.startsWith("/data/app/"))
                || (selfData != null && selfData.startsWith("/data/user/0/"));
        if (entry.apkPath != null && !entry.apkPath.isEmpty()) {
            java.io.File viewApk = new java.io.File("/data/app/" + entry.packageName + "-1/base.apk");
            String src = (guestAppView || viewApk.isFile()) ? viewApk.getPath() : entry.apkPath;
            ai.sourceDir = ai.publicSourceDir = src;
        }
        if (entry.splitApks != null && entry.splitApks.length > 0) {
            String[] splits = entry.splitApks.clone();
            for (int i = 0; i < splits.length; i++) {
                if (splits[i] == null || splits[i].isEmpty()) continue;
                java.io.File viewSplit = new java.io.File(
                        "/data/app/" + entry.packageName + "-1",
                        new java.io.File(splits[i]).getName());
                if (guestAppView || viewSplit.isFile()) splits[i] = viewSplit.getPath();
            }
            ai.splitSourceDirs = splits;
            ai.splitPublicSourceDirs = splits.clone();
            if (entry.splitNames != null && entry.splitNames.length == entry.splitApks.length) {
                ai.splitNames = entry.splitNames.clone();
            }
        }
        if (entry.nativePath != null && !entry.nativePath.isEmpty()) {
            java.io.File viewLib = new java.io.File("/data/app/" + entry.packageName + "-1/lib/arm64");
            ai.nativeLibraryDir = (guestAppView || viewLib.isDirectory()) ? viewLib.getPath() : entry.nativePath;
            ai.primaryCpuAbi = SdApkPackage.INSTALLED_ABI;
        }
        if (brokerOrRemote || (selfData != null && selfData.startsWith("/data/user/0/"))) {
            ai.dataDir = "/data/user/0/" + entry.packageName;
            ai.credentialProtectedDataDir = ai.dataDir;
            ai.deviceProtectedDataDir = "/data/user_de/0/" + entry.packageName;
        } else if (entry.dataPath != null && !entry.dataPath.isEmpty()) {
            ai.dataDir = entry.dataPath;
        }
        if ((flags & PackageManager.GET_META_DATA) != 0 && entry.appMetaData != null) {
            Bundle meta = new Bundle(entry.appMetaData);
            if (SdGmsPolicy.isFakeSignatureAllowed(entry.packageName)
                    && !SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)
                    && !"org.saildroid.manager".equals(SdApkPackage.NAME)) {
                meta.remove("fake-signature");
            }
            ai.metaData = meta;
        }
        return ai;
    }

    private static PackageInfo crossAppPackageInfo(String name, int flags){
        CrossAppEntry entry = loadCrossAppEntry(name);
        if (entry == null) return null;
        ApplicationInfo ai = buildCrossApplicationInfo(entry, flags);
        PackageInfo pi = new PackageInfo();
        pi.packageName = name;
        pi.applicationInfo = ai;
        pi.versionName = entry.versionName;
        pi.versionCode = entry.versionCode;
        pi.firstInstallTime = entry.installTime;
        pi.lastUpdateTime = entry.installTime;
        if (entry.splitNames != null && entry.splitNames.length > 0) {
            pi.splitNames = entry.splitNames.clone();
        }
        if ((flags & PackageManager.GET_PERMISSIONS) != 0 && entry.requestedPermissions != null && entry.requestedPermissions.length > 0) {
            boolean hideFakeSig = SdGmsPolicy.isFakeSignatureAllowed(name)
                    && !SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)
                    && !"org.saildroid.manager".equals(SdApkPackage.NAME);
            if (hideFakeSig) {
                ArrayList<String> filtered = new ArrayList<String>(entry.requestedPermissions.length);
                for (String perm : entry.requestedPermissions) {
                    if (!SdGmsPolicy.FAKE_SIGNATURE_PERMISSION.equals(perm)) {
                        filtered.add(perm);
                    }
                }
                pi.requestedPermissions = filtered.toArray(new String[filtered.size()]);
            } else {
                pi.requestedPermissions = entry.requestedPermissions.clone();
            }
            int[] pflags = new int[pi.requestedPermissions.length];
            Arrays.fill(pflags, PackageInfo.REQUESTED_PERMISSION_REQUIRED | PackageInfo.REQUESTED_PERMISSION_GRANTED);
            pi.requestedPermissionsFlags = pflags;
        }
        if ((flags & (PackageManager.GET_SIGNATURES | PackageManager.GET_SIGNING_CERTIFICATES)) != 0) {
            Signature[] spoofed = null;
            if (SdGmsPolicy.isFakeSignatureAllowed(name)) {
                spoofed = SdGmsPolicy.spoofedSignaturesFromHex(name, entry.fakeSignature);
                if (spoofed == null) {
                    ensureCrossApkMetaData(entry);
                    spoofed = SdGmsPolicy.resolveSpoofedSignatures(name, entry.appMetaData, entry.apkPath);
                }
            }
            if (spoofed != null && spoofed.length > 0) {
                if ((flags & PackageManager.GET_SIGNATURES) != 0) {
                    pi.signatures = spoofed.clone();
                }
                if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0) {
                    pi.signingInfo = buildSigningInfo(spoofed);
                }
            } else {
                ensureCrossApkSigningDetails(entry);
                PackageParser.SigningDetails details = entry.signingDetails;
                if (details != null) {
                    if ((flags & PackageManager.GET_SIGNATURES) != 0) {
                        if (details.hasPastSigningCertificates()
                                && details.pastSigningCertificates != null
                                && details.pastSigningCertificates.length > 0) {
                            pi.signatures = new Signature[]{details.pastSigningCertificates[0]};
                        } else if (details.signatures != null) {
                            pi.signatures = details.signatures.clone();
                        }
                    }
                    if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0) {
                        pi.signingInfo = new SigningInfo(details);
                    }
                } else if (entry.signatures != null) {
                    if ((flags & PackageManager.GET_SIGNATURES) != 0) {
                        pi.signatures = entry.signatures.clone();
                    }
                    if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0) {
                        pi.signingInfo = buildSigningInfo(entry.signatures);
                    }
                }
            }
        }
        return pi;
    }

    private ApplicationInfo app(String name){
        return app(name, 0);
    }

    private ApplicationInfo app(String name, int flags){
        if(SdApkPackage.NAME.equals(name))return SdApkPackage.applicationInfo();
        if("android".equals(name)){
            ApplicationInfo value=new ApplicationInfo();
            value.packageName="android";
            value.name=value.className="android.app.Application";
            value.processName="android";
            value.uid=Process.SYSTEM_UID;
            value.sourceDir=value.publicSourceDir=platformFrameworkApkPath();
            value.flags=ApplicationInfo.FLAG_SYSTEM|ApplicationInfo.FLAG_INSTALLED;
            value.targetSdkVersion=28;
            value.enabled=true;
            Bundle meta=new Bundle();
            meta.putString("com.android.webview.WebViewLibrary","webviewchromium");
            value.metaData=meta;
            return value;
        }
        ApplicationInfo inst=SdInstrumentation.applicationInfo(name);
        if(inst!=null)return inst;
        return buildCrossApplicationInfo(loadCrossAppEntry(name), flags);
    }

    private PackageInfo info(String name,int flags){
        if(SdApkPackage.NAME.equals(name))return SdApkPackage.packageInfo(flags);
        if(SdInstrumentation.applicationInfo(name)!=null)return SdInstrumentation.packageInfo(name);
        if("android".equals(name)){
            PackageInfo result=new PackageInfo();
            result.packageName="android";
            result.applicationInfo=app("android", flags);
            result.versionCode=28;
            result.versionName="9";
            result.signatures=platformSignatures();
            if((flags&PackageManager.GET_SIGNING_CERTIFICATES)!=0)result.signingInfo=buildSigningInfo(result.signatures);
            return result;
        }
        return crossAppPackageInfo(name, flags);
    }

    private static boolean callerDeclaresPermission(String perm) {
        try {
            if (SdApkPackage.NAME.isEmpty()) {
                String remotePkg = remoteCallerPackage();
                CrossAppEntry ce = remotePkg != null ? loadCrossAppEntry(remotePkg) : null;
                if (ce != null && ce.requestedPermissions != null) {
                    for (String req : ce.requestedPermissions) {
                        if (req.equals(perm)) return true;
                    }
                }
                return false;
            }
            ArrayList<String> req = SdApkPackage.parsed().requestedPermissions;
            return req != null && req.contains(perm);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean callerCanEnumerateInstalledApps() {
        if ("org.saildroid.manager".equals(SdApkPackage.NAME) || SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)) {
            return true;
        }
        return callerDeclaresPermission("android.permission.QUERY_ALL_PACKAGES")
                || callerDeclaresPermission("com.android.permission.GET_INSTALLED_APPS");
    }

    static java.io.File appsDirectory() {
        return new java.io.File(System.getProperty("saidroid.apps.directory", "/home/art/apps"));
    }

    static List<ApplicationInfo> commandApplications() {
        List<ApplicationInfo> visible = new ArrayList<>();
        visible.add(SdApkPackage.applicationInfo());
        visible.add(instance.app("android"));
        boolean all = callerDeclaresPermission("android.permission.QUERY_ALL_PACKAGES");
        Set<String> queries = all ? Collections.emptySet() : SdPackageCommand.manifestQueries();
        Set<String> candidates = enumerateCrossPackageNames();
        candidates.addAll(queries);
        for (String name : candidates) {
            if (!validCrossPackageName(name) || SdApkPackage.NAME.equals(name)) continue;
            if (!all && !queries.contains(name)
                    && (SdGmsPolicy.extraAppFlags(name) & ApplicationInfo.FLAG_SYSTEM) == 0) continue;
            ApplicationInfo app = buildCrossApplicationInfo(loadCrossAppEntry(name), 0);
            if (app != null) visible.add(app);
        }
        return visible;
    }

    private static Set<String> enumerateCrossPackageNames() {
        LinkedHashSet<String> names = new LinkedHashSet<String>();
        try {
            java.io.File appsDir = appsDirectory();
            java.io.File[] dirs = appsDir.listFiles();
            if (dirs != null) {
                for (java.io.File d : dirs) {
                    String n = d.getName();
                    if (d.isDirectory() && validCrossPackageName(n) && !SdApkPackage.NAME.equals(n)) {
                        names.add(n);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        for (String n : SdIntentRegistry.installedPackageNames()) {
            if (validCrossPackageName(n) && !SdApkPackage.NAME.equals(n)) {
                names.add(n);
            }
        }
        return names;
    }

    private synchronized int permission(String name,String owner)throws Exception{
        if(SdGmsPolicy.FAKE_SIGNATURE_PERMISSION.equals(name)){
            return SdGmsPolicy.isFakeSignatureAllowed(owner)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        if(SdApkPackage.NAME.equals(owner)){
            if("com.android.permission.GET_INSTALLED_APPS".equals(name)
                    ||"android.permission.QUERY_ALL_PACKAGES".equals(name)
                    ||"android.permission.POST_NOTIFICATIONS".equals(name)
                    ||"android.permission.SCHEDULE_EXACT_ALARM".equals(name)
                    ||"android.permission.USE_EXACT_ALARM".equals(name)
                    ||"android.permission.HIGH_SAMPLING_RATE_SENSORS".equals(name)
                    ||"android.permission.DETECT_SCREEN_CAPTURE".equals(name)
                    ||(name!=null&&name.startsWith("android.permission.FOREGROUND_SERVICE_"))){
                return callerDeclaresPermission(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
            }
            if("android.permission.ACCESS_BACKGROUND_LOCATION".equals(name)){
                if(!callerDeclaresPermission(name)&&!callerDeclaresPermission("android.permission.ACCESS_FINE_LOCATION")
                        &&!callerDeclaresPermission("android.permission.ACCESS_COARSE_LOCATION")){
                    return PackageManager.PERMISSION_DENIED;
                }
                if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
                return (permissions.holds("android.permission.ACCESS_FINE_LOCATION")
                        ||permissions.holds("android.permission.ACCESS_COARSE_LOCATION"))
                        ?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
            }
            if("android.permission.READ_MEDIA_IMAGES".equals(name)
                    ||"android.permission.READ_MEDIA_VIDEO".equals(name)
                    ||"android.permission.READ_MEDIA_AUDIO".equals(name)){
                if(!callerDeclaresPermission(name)&&!callerDeclaresPermission("android.permission.READ_EXTERNAL_STORAGE")){
                    return PackageManager.PERMISSION_DENIED;
                }
                name="android.permission.READ_EXTERNAL_STORAGE";
            }
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            return permissions.holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        ApplicationInfo runner=SdInstrumentation.applicationInfo(owner);
        if(runner!=null){
            return new SdAppPermissions(runner.sourceDir,owner).holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        CrossAppEntry cross=loadCrossAppEntry(owner);
        if(cross!=null&&cross.requestedPermissions!=null&&name!=null){
            for(String req:cross.requestedPermissions){
                if(name.equals(req)){
                    PermissionInfo pi=permissionInfo(name,0);
                    int base=pi!=null?(pi.protectionLevel&PermissionInfo.PROTECTION_MASK_BASE):PermissionInfo.PROTECTION_NORMAL;
                    if(base==PermissionInfo.PROTECTION_NORMAL||SdGmsPolicy.isGmsPackage(owner)){
                        return PackageManager.PERMISSION_GRANTED;
                    }
                    break;
                }
            }
        }
        return PackageManager.PERMISSION_DENIED;
    }
    private static ProviderInfo provider(String authority,int flags){
        if(SdDocumentsProvider.AUTHORITY.equals(authority))return SdDocumentsProvider.info();
        if(SdClipboardProvider.AUTHORITY.equals(authority))return SdClipboardProvider.info();
        boolean disabled=(flags&(PackageManager.GET_DISABLED_COMPONENTS|PackageManager.MATCH_DISABLED_COMPONENTS))!=0;
        for(PackageParser.Provider p:SdApkPackage.parsed().providers){
            if(p.info.authority==null||!Arrays.asList(p.info.authority.split(";")).contains(authority))continue;
            ComponentName cn=new ComponentName(SdApkPackage.NAME,p.info.name);
            boolean enabled=SdComponentState.enabled(cn,p.info.enabled);
            if(!enabled&&!disabled)return null;
            ProviderInfo result=new ProviderInfo(p.info);
            result.enabled=enabled;
            result.applicationInfo=SdApkPackage.applicationInfo();
            result.metaData=p.metaData;
            return result;
        }
        return SdIntentRegistry.resolveProviderByAuthority(authority, SdApkPackage.NAME);
    }
    private static final Set<String> CORE_FEATURES = new LinkedHashSet<String>(Arrays.asList(
            "android.hardware.touchscreen",
            "android.hardware.touchscreen.multitouch",
            "android.hardware.touchscreen.multitouch.distinct",
            "android.hardware.faketouch",
            "android.hardware.wifi",
            "android.hardware.screen.portrait",
            "android.hardware.screen.landscape",
            "android.software.webview"
    ));
    static List<FeatureInfo> availableFeatures() {
        ArrayList<FeatureInfo> list=new ArrayList<FeatureInfo>();
        for(String f:CORE_FEATURES)list.add(featureInfo(f));
        try{if(Build.VERSION.SDK_INT==28&&SdSipService.available())list.add(featureInfo(PackageManager.FEATURE_SIP));}catch(Throwable ignored){}
        try{if(SdRtp.available())list.add(featureInfo(PackageManager.FEATURE_SIP_VOIP));}catch(Throwable ignored){}
        try{if(SdAudio.recordingAvailable())list.add(featureInfo("android.hardware.microphone"));}catch(Throwable ignored){}
        try{if(SdFingerprintService.hasHardware())list.add(featureInfo(PackageManager.FEATURE_FINGERPRINT));}catch(Throwable ignored){}
        try{if(SdCamera.available())list.add(featureInfo("android.hardware.camera.any"));}catch(Throwable ignored){}
        try{
            int vkVer=SdWindowHost.vulkanApiVersion();
            int vkLvl=SdWindowHost.vulkanHardwareLevel();
            if(vkVer>0)list.add(featureInfo(PackageManager.FEATURE_VULKAN_HARDWARE_VERSION,vkVer));
            if(vkLvl>=0)list.add(featureInfo(PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL,vkLvl));
        }catch(Throwable ignored){}
        return list;
    }

    private static FeatureInfo featureInfo(String name){
        FeatureInfo fi=new FeatureInfo();fi.name=name;return fi;
    }
    private static FeatureInfo featureInfo(String name,int version){
        FeatureInfo fi=new FeatureInfo();fi.name=name;fi.version=version;return fi;
    }
    private static final Map<String, Integer> MODERN_PERMISSIONS;
    static {
        Map<String, Integer> m = new HashMap<String, Integer>();
        m.put("com.android.permission.GET_INSTALLED_APPS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.QUERY_ALL_PACKAGES", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.POST_NOTIFICATIONS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.READ_MEDIA_IMAGES", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_VIDEO", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_AUDIO", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_VISUAL_USER_SELECTED", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.SCHEDULE_EXACT_ALARM", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.USE_EXACT_ALARM", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.MANAGE_EXTERNAL_STORAGE", PermissionInfo.PROTECTION_SIGNATURE | PermissionInfo.PROTECTION_FLAG_APPOP);
        m.put("android.permission.FOREGROUND_SERVICE_DATA_SYNC", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_LOCATION", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_CONNECTED_DEVICE", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_SPECIAL_USE", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.HIGH_SAMPLING_RATE_SENSORS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.DETECT_SCREEN_CAPTURE", PermissionInfo.PROTECTION_NORMAL);
        m.put(SdGmsPolicy.FAKE_SIGNATURE_PERMISSION, PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.ACCESS_BACKGROUND_LOCATION", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.ACTIVITY_RECOGNITION", PermissionInfo.PROTECTION_DANGEROUS);
        MODERN_PERMISSIONS = Collections.unmodifiableMap(m);
    }
    private static PackageParser.Package platform;
    private static synchronized PermissionInfo permissionInfo(String name,int flags)throws Exception{
        if(name==null)throw new IllegalArgumentException("Permission name required");
        if(!SdApkPackage.NAME.isEmpty()){
            for(PackageParser.Permission p:SdApkPackage.parsed().permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        }
        if(platform==null){platform=new PackageParser().parsePackage(new java.io.File(System.getenv("ANDROID_ROOT")+"/framework/framework-res.apk"),0);if(!"android".equals(platform.packageName))throw new SecurityException("Platform permission manifest identity differs");}
        for(PackageParser.Permission p:platform.permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        Integer modern=MODERN_PERMISSIONS.get(name);
        if(modern!=null){
            PermissionInfo out=new PermissionInfo();
            out.name=name;
            out.packageName="android";
            out.protectionLevel=modern.intValue();
            out.nonLocalizedLabel=name;
            return out;
        }
        return SdIntentRegistry.resolvePermission(name);
    }
    private static volatile int[] cachedProcessGids;
    private static int[] readProcessGids()throws java.io.IOException{
        int[] existing=cachedProcessGids;
        if(existing!=null)return existing.clone();
        try(java.io.BufferedReader reader=new java.io.BufferedReader(new java.io.FileReader("/proc/self/status"))){
            String line;
            while((line=reader.readLine())!=null){
                if(!line.startsWith("Groups:"))continue;
                int len=line.length(),i=7;
                int count=0;
                while(i<len){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    count++;
                    while(i<len&&line.charAt(i)>' ')i++;
                }
                if(count==0){cachedProcessGids=new int[0];return new int[0];}
                int[] ids=new int[count];
                int idx=0;
                i=7;
                while(i<len&&idx<count){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    int start=i;
                    while(i<len&&line.charAt(i)>' ')i++;
                    ids[idx++]=Integer.parseInt(line.substring(start,i));
                }
                cachedProcessGids=ids;
                return ids.clone();
            }
        }
        throw new IllegalStateException("Process group information unavailable");
    }
    @Override public Object invoke(Object proxy,Method method,Object[] a)throws Throwable{
        String n=method.getName();if(n.equals("asBinder"))return binder;if(n.equals("toString"))return "SailDroid APK package service";if(n.equals("hashCode"))return System.identityHashCode(proxy);if(n.equals("equals"))return proxy==a[0];
        // This runtime starts installed APKs in normal mode and has no
        // Android system-server safe-mode boot transition.
        if(n.equals("isSafeMode"))return false;
        if(n.equals("getApplicationInfo"))return app((String)a[0],a!=null&&a.length>1&&a[1] instanceof Integer?(Integer)a[1]:0);if(n.equals("getPackageInfo"))return info((String)a[0],(Integer)a[1]);
        if(n.equals("notifyPackageUse")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("Usage package mismatch");
            synchronized(useTimes){useTimes.put((Integer)a[1],SystemClock.elapsedRealtime());}return null;
        }
        if(n.equals("notifyDexLoad")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("DEX owner mismatch");
            synchronized(loadedDex){if(loadedDex.size()<512)loadedDex.add(String.valueOf(a[1])+"|"+String.valueOf(a[2])+"|"+String.valueOf(a[3]));}return null;
        }
        if(n.equals("getPackageUid")){ApplicationInfo app=app((String)a[0]);return app==null?-1:app.uid;}
        if(n.equals("getPackagesForUid")){
            int uid=(Integer)a[0];
            if(uid==Process.myUid()){
                String remotePkg=remoteCallerPackage();
                if(remotePkg!=null&&!remotePkg.isEmpty())return new String[]{remotePkg};
                return new String[]{SdApkPackage.NAME};
            }
            return uid==Process.SYSTEM_UID?new String[]{"android"}:null;
        }
        if(n.equals("getNameForUid")){
            int uid=(Integer)a[0];
            if(uid==Process.myUid()){
                String remotePkg=remoteCallerPackage();
                if(remotePkg!=null&&!remotePkg.isEmpty())return remotePkg;
                return SdApkPackage.NAME;
            }
            return null;
        }
        if(n.equals("getPackageGids")){if(app((String)a[0])==null)return null;return readProcessGids();}
        if(n.equals("checkPermission"))return permission((String)a[0],(String)a[1]);
        if(n.equals("checkUidPermission")){
            if((Integer)a[1]!=Process.myUid())return PackageManager.PERMISSION_DENIED;
            if(SdApkPackage.NAME.isEmpty()){
                String remotePkg=remoteCallerPackage();
                return remotePkg!=null?permission((String)a[0],remotePkg):PackageManager.PERMISSION_DENIED;
            }
            return permission((String)a[0],SdApkPackage.NAME);
        }
        if(n.equals("shouldShowRequestPermissionRationale")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission rationale query unavailable");
            if(!SdApkPackage.NAME.equals(a[1])&&SdInstrumentation.applicationInfo((String)a[1])==null)throw new SecurityException("Permission rationale package mismatch");
            if(!SdApkPackage.NAME.equals(a[1]))return false;
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            boolean result=permissions.shouldShowRationale((String)a[0]);
            System.err.println("SDPERMISSION=rationale|permission="+a[0]+"|result="+result);return result;
        }
        if(n.equals("isPermissionRevokedByPolicy")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission policy query unavailable");
            return false;
        }
        if(n.equals("isPackageAvailable"))return app((String)a[0])!=null;
        if(n.equals("isInstantApp")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user instant application query unavailable");
            ApplicationInfo value=app((String)a[0]);
            // This installation store deploys full APKs only. Read the real
            // parsed ApplicationInfo flag; do not advertise an instant installer.
            return value!=null&&value.isInstantApp();
        }
        if(n.equals("getPermissionInfo"))return permissionInfo((String)a[0],(Integer)a[2]);
        if(n.equals("getInstrumentationInfo"))return SdInstrumentation.info((ComponentName)a[0]);
        if(n.equals("getActivityInfo"))return SdApkPackage.activityInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("getServiceInfo"))return SdApkPackage.serviceInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentServices"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveService")){List<ResolveInfo> results=SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("getReceiverInfo"))return SdApkPackage.receiverInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentReceivers")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user receiver query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveReceivers((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("getProviderInfo"))return SdApkPackage.providerInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentContentProviders")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user provider query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveProviders((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("queryContentProviders")){
            String proc=(String)a[0];int uid=(Integer)a[1];int flags=(Integer)a[2];
            if(proc!=null&&uid!=Process.myUid())return new ParceledListSlice<ProviderInfo>(Collections.<ProviderInfo>emptyList());
            PackageInfo pkg=SdApkPackage.packageInfo(PackageManager.GET_PROVIDERS|flags);
            ArrayList<ProviderInfo> list=new ArrayList<ProviderInfo>();
            if(pkg.providers!=null)for(ProviderInfo p:pkg.providers)if(proc==null||proc.equals(SdApkPackage.providerProcess(p)))list.add(p);
            return new ParceledListSlice<ProviderInfo>(list);
        }
        if(n.equals("queryIntentActivities"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveIntent")){List<ResolveInfo> results=SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("resolveContentProvider"))return provider((String)a[0],a.length>1?(Integer)a[1]:0);
        if(n.equals("getInstalledPackages")){
            int flags=(Integer)a[0];
            ArrayList<PackageInfo> list=new ArrayList<PackageInfo>();
            if(!SdApkPackage.NAME.isEmpty())list.add(info(SdApkPackage.NAME,flags));
            list.add(info("android",flags));
            if(callerCanEnumerateInstalledApps()){
                for(String pkg:enumerateCrossPackageNames()){
                    PackageInfo pi=crossAppPackageInfo(pkg,flags);
                    if(pi!=null)list.add(pi);
                }
            }else if(SdApkPackage.NAME.isEmpty()){
                String remotePkg=remoteCallerPackage();
                if(remotePkg!=null){
                    PackageInfo pi=crossAppPackageInfo(remotePkg,flags);
                    if(pi!=null)list.add(pi);
                }
            }
            return new ParceledListSlice<PackageInfo>(list);
        }
        if(n.equals("getPackagesHoldingPermissions")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission inventory unavailable");
            ArrayList<PackageInfo> result=new ArrayList<PackageInfo>();
            for(String name:(String[])a[0])if(permission(name,SdApkPackage.NAME)==PackageManager.PERMISSION_GRANTED){result.add(info(SdApkPackage.NAME,(Integer)a[1]));break;}
            return new ParceledListSlice<PackageInfo>(result);
        }
        if(n.equals("getInstalledApplications")){
            int flags=a!=null&&a.length>0&&a[0] instanceof Integer?(Integer)a[0]:0;
            ArrayList<ApplicationInfo> list=new ArrayList<ApplicationInfo>();
            if(!SdApkPackage.NAME.isEmpty())list.add(app(SdApkPackage.NAME,flags));
            list.add(app("android",flags));
            if(callerCanEnumerateInstalledApps()){
                for(String pkg:enumerateCrossPackageNames()){
                    ApplicationInfo ai=buildCrossApplicationInfo(loadCrossAppEntry(pkg),flags);
                    if(ai!=null)list.add(ai);
                }
            }else if(SdApkPackage.NAME.isEmpty()){
                String remotePkg=remoteCallerPackage();
                if(remotePkg!=null){
                    ApplicationInfo ai=buildCrossApplicationInfo(loadCrossAppEntry(remotePkg),flags);
                    if(ai!=null)list.add(ai);
                }
            }
            return new ParceledListSlice<ApplicationInfo>(list);
        }
        if(n.equals("getApplicationEnabledSetting")){ApplicationInfo app=app((String)a[0]);if(app==null)throw new IllegalArgumentException("Unknown package");return app.enabled?PackageManager.COMPONENT_ENABLED_STATE_DEFAULT:PackageManager.COMPONENT_ENABLED_STATE_DISABLED;}
        if(n.equals("getComponentEnabledSetting")){
            return SdComponentState.get((ComponentName)a[0],(Integer)a[1]);
        }
        if(n.equals("setComponentEnabledSetting")){
            SdComponentState.set((ComponentName)a[0],(Integer)a[1],(Integer)a[2],(Integer)a[3]);
            return null;
        }
        if(n.equals("canRequestPackageInstalls")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user install policy query unavailable");
            if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package: "+a[0]);
            if("org.saildroid.manager".equals(a[0]))return true;
            if(SdApkPackage.NAME.equals(a[0])){
                PackageInfo self=info(SdApkPackage.NAME,PackageManager.GET_PERMISSIONS);
                if(self!=null&&self.requestedPermissions!=null){
                    for(String perm:self.requestedPermissions){
                        if(android.Manifest.permission.REQUEST_INSTALL_PACKAGES.equals(perm))return true;
                    }
                }
            }
            return false;
        }
        if(n.equals("getPackageInstaller"))return SdPackageInstaller.service();
        if(n.equals("hasSystemFeature")){
            String feature=(String)a[0];
            int reqVersion=(Integer)a[1];
            if (CORE_FEATURES.contains(feature)) return reqVersion <= 0;
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(feature)) {
                try { int v = SdWindowHost.vulkanApiVersion(); return v > 0 && v >= reqVersion; } catch (Throwable ignored) { return false; }
            }
            if (PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL.equals(feature)) {
                try { int l = SdWindowHost.vulkanHardwareLevel(); return l >= 0 && l >= reqVersion; } catch (Throwable ignored) { return false; }
            }
            if (PackageManager.FEATURE_SIP.equals(feature)) return reqVersion == 0 && Build.VERSION.SDK_INT == 28 && SdSipService.available();
            if (PackageManager.FEATURE_SIP_VOIP.equals(feature)) return reqVersion == 0 && SdRtp.available();
            if ("android.hardware.microphone".equals(feature)) return reqVersion == 0 && SdAudio.recordingAvailable();
            if (PackageManager.FEATURE_FINGERPRINT.equals(feature)) return reqVersion == 0 && SdFingerprintService.hasHardware();
            if(reqVersion!=0||!("android.hardware.camera".equals(feature)||"android.hardware.camera.any".equals(feature)||"android.hardware.camera.front".equals(feature))||!SdCamera.available())return false;
            if("android.hardware.camera.any".equals(feature))return true;
            int facing="android.hardware.camera.front".equals(feature)?android.hardware.Camera.CameraInfo.CAMERA_FACING_FRONT:android.hardware.Camera.CameraInfo.CAMERA_FACING_BACK;
            for(int index=0;index<android.hardware.Camera.getNumberOfCameras();index++){
                android.hardware.Camera.CameraInfo info=new android.hardware.Camera.CameraInfo();android.hardware.Camera.getCameraInfo(index,info);
                if(info.facing==facing)return true;
            }
            return false;
        }
        if(n.equals("getSystemAvailableFeatures"))
            return new ParceledListSlice<FeatureInfo>(availableFeatures());
        if(n.equals("checkSignatures")){
            String p1=(String)a[0],p2=(String)a[1];
            PackageInfo pi1=info(p1,PackageManager.GET_SIGNATURES);
            PackageInfo pi2=info(p2,PackageManager.GET_SIGNATURES);
            if(pi1==null||pi2==null)return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            if(p1.equals(p2))return PackageManager.SIGNATURE_MATCH;
            if(pi1.signatures!=null&&pi2.signatures!=null&&Arrays.equals(pi1.signatures,pi2.signatures)){
                return PackageManager.SIGNATURE_MATCH;
            }
            return PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("checkUidSignatures")){
            int u1=(Integer)a[0],u2=(Integer)a[1];
            if((u1!=Process.myUid()&&u1!=Process.SYSTEM_UID)||(u2!=Process.myUid()&&u2!=Process.SYSTEM_UID))
                return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            return u1==u2?PackageManager.SIGNATURE_MATCH:PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("getTargetSdkVersion")){
            ApplicationInfo ai=app((String)a[0]);
            if(ai==null)throw new RemoteException("Unknown package: "+a[0]);
            return ai.targetSdkVersion;
        }
        if(n.equals("hasSystemUidErrors"))return false;
        if(n.equals("getSystemSharedLibraryNames"))return SdSharedLibraries.names();
        if(n.equals("getAllPermissionGroups"))return new ParceledListSlice<android.content.pm.PermissionGroupInfo>(Collections.<android.content.pm.PermissionGroupInfo>emptyList());
        if(n.equals("queryPermissionsByGroup"))return new ParceledListSlice<PermissionInfo>(Collections.<PermissionInfo>emptyList());
        if(n.equals("getPermissionGroupInfo"))return null;
        if(n.equals("getChangedPackages"))return null;
        if(n.equals("getHarmfulAppWarning"))return null;
        if(n.equals("getApplicationHiddenSettingAsUser"))return false;
        if(n.equals("getPackageInfoVersioned")){
            VersionedPackage vp=(VersionedPackage)a[0];
            if(vp==null)return null;
            PackageInfo pi=info(vp.getPackageName(),(Integer)a[1]);
            if(pi==null)return null;
            long req=vp.getLongVersionCode();
            return (req==PackageManager.VERSION_CODE_HIGHEST||req==pi.getLongVersionCode())?pi:null;
        }
        if(n.equals("hasSigningCertificate"))return packageHasSigningCertificate((String)a[0],(byte[])a[1],(Integer)a[2]);
        if(n.equals("hasUidSigningCertificate")){
            int uid=(Integer)a[0];
            String pkg=uid==Process.myUid()?SdApkPackage.NAME:(uid==Process.SYSTEM_UID?"android":null);
            return pkg!=null&&packageHasSigningCertificate(pkg,(byte[])a[1],(Integer)a[2]);
        }
        if(n.equals("getInstallerPackageName")){if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package: "+a[0]);return null;}
        if(n.equals("getPermissionControllerPackageName"))return SdActivityHost.PERMISSION_CONTROLLER_PACKAGE;
        if(n.equals("isPackageSuspendedForUser")){if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package");return false;}
        throw SdRuntimeDiagnostics.unsupported("APK package service",method);
    }

    private static byte[] extractSignatureBytes(Signature sig) {
        try {
            return sig.toByteArray();
        } catch (NoSuchMethodError ignored) {
            try {
                Field f = Signature.class.getDeclaredField("mSignature");
                f.setAccessible(true);
                byte[] raw = (byte[]) f.get(sig);
                return raw != null ? raw.clone() : null;
            } catch (Throwable t) {
                return null;
            }
        }
    }

    private static boolean certBytesMatch(Signature sig, byte[] cert, int type) {
        if (sig == null || cert == null) return false;
        byte[] raw = extractSignatureBytes(sig);
        if (raw == null) return false;
        if (type == PackageManager.CERT_INPUT_RAW_X509) {
            return Arrays.equals(raw, cert);
        }
        if (type == PackageManager.CERT_INPUT_SHA256) {
            try {
                byte[] digest = java.security.MessageDigest.getInstance("SHA-256").digest(raw);
                return Arrays.equals(digest, cert);
            } catch (java.security.NoSuchAlgorithmException e) {
                return false;
            }
        }
        return false;
    }

    private boolean packageHasSigningCertificate(String pkgName, byte[] cert, int type) {
        if (pkgName == null || cert == null) return false;
        if (type != PackageManager.CERT_INPUT_RAW_X509 && type != PackageManager.CERT_INPUT_SHA256) {
            return false;
        }
        PackageInfo pi = info(pkgName, PackageManager.GET_SIGNATURES);
        if (pi == null) return false;
        if (pi.signatures != null) {
            for (Signature s : pi.signatures) {
                if (certBytesMatch(s, cert, type)) return true;
            }
        }
        try {
            PackageInfo piV3 = info(pkgName, PackageManager.GET_SIGNING_CERTIFICATES);
            if (piV3 != null && piV3.signingInfo != null) {
                Signature[] cur = piV3.signingInfo.getApkContentsSigners();
                if (cur != null) {
                    for (Signature s : cur) {
                        if (certBytesMatch(s, cert, type)) return true;
                    }
                }
                Signature[] hist = piV3.signingInfo.getSigningCertificateHistory();
                if (hist != null) {
                    for (Signature s : hist) {
                        if (certBytesMatch(s, cert, type)) return true;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private final class PackageManagerStub extends android.content.pm.IPackageManager.Stub {
        @Override
        public IBinder asBinder() {
            return binder;
        }

        private Object dispatch(int index, Object[] args) throws RemoteException {
            try {
                return SdPackageManagerService.this.invoke(this, STUB_METHODS[index], args);
            } catch (RemoteException | RuntimeException | Error e) {
                throw e;
            } catch (Throwable t) {
                RemoteException re = new RemoteException(t.getMessage());
                re.initCause(t);
                throw re;
            }
        }
        @Override
        public void checkPackageStartable(java.lang.String p0, int p1) throws android.os.RemoteException {
            dispatch(0, new Object[]{p0, p1});
        }
        @Override
        public boolean isPackageAvailable(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(1, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public android.content.pm.PackageInfo getPackageInfo(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.PackageInfo) dispatch(2, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.PackageInfo getPackageInfoVersioned(android.content.pm.VersionedPackage p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.PackageInfo) dispatch(3, new Object[]{p0, p1, p2});
        }
        @Override
        public int getPackageUid(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return ((Integer) dispatch(4, new Object[]{p0, p1, p2})).intValue();
        }
        @Override
        public int[] getPackageGids(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return (int[]) dispatch(5, new Object[]{p0, p1, p2});
        }
        @Override
        public java.lang.String[] currentToCanonicalPackageNames(java.lang.String[] p0) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(6, new Object[]{p0});
        }
        @Override
        public java.lang.String[] canonicalToCurrentPackageNames(java.lang.String[] p0) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(7, new Object[]{p0});
        }
        @Override
        public android.content.pm.PermissionInfo getPermissionInfo(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.PermissionInfo) dispatch(8, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.ParceledListSlice queryPermissionsByGroup(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(9, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.PermissionGroupInfo getPermissionGroupInfo(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.PermissionGroupInfo) dispatch(10, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.ParceledListSlice getAllPermissionGroups(int p0) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(11, new Object[]{p0});
        }
        @Override
        public android.content.pm.ApplicationInfo getApplicationInfo(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ApplicationInfo) dispatch(12, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.ActivityInfo getActivityInfo(android.content.ComponentName p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ActivityInfo) dispatch(13, new Object[]{p0, p1, p2});
        }
        @Override
        public boolean activitySupportsIntent(android.content.ComponentName p0, android.content.Intent p1, java.lang.String p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(14, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public android.content.pm.ActivityInfo getReceiverInfo(android.content.ComponentName p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ActivityInfo) dispatch(15, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.ServiceInfo getServiceInfo(android.content.ComponentName p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ServiceInfo) dispatch(16, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.ProviderInfo getProviderInfo(android.content.ComponentName p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ProviderInfo) dispatch(17, new Object[]{p0, p1, p2});
        }
        @Override
        public int checkPermission(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return ((Integer) dispatch(18, new Object[]{p0, p1, p2})).intValue();
        }
        @Override
        public int checkUidPermission(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(19, new Object[]{p0, p1})).intValue();
        }
        @Override
        public boolean addPermission(android.content.pm.PermissionInfo p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(20, new Object[]{p0})).booleanValue();
        }
        @Override
        public void removePermission(java.lang.String p0) throws android.os.RemoteException {
            dispatch(21, new Object[]{p0});
        }
        @Override
        public void grantRuntimePermission(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            dispatch(22, new Object[]{p0, p1, p2});
        }
        @Override
        public void revokeRuntimePermission(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            dispatch(23, new Object[]{p0, p1, p2});
        }
        @Override
        public void resetRuntimePermissions() throws android.os.RemoteException {
            dispatch(24, null);
        }
        @Override
        public int getPermissionFlags(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return ((Integer) dispatch(25, new Object[]{p0, p1, p2})).intValue();
        }
        @Override
        public void updatePermissionFlags(java.lang.String p0, java.lang.String p1, int p2, int p3, int p4) throws android.os.RemoteException {
            dispatch(26, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void updatePermissionFlagsForAllApps(int p0, int p1, int p2) throws android.os.RemoteException {
            dispatch(27, new Object[]{p0, p1, p2});
        }
        @Override
        public boolean shouldShowRequestPermissionRationale(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(28, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public boolean isProtectedBroadcast(java.lang.String p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(29, new Object[]{p0})).booleanValue();
        }
        @Override
        public int checkSignatures(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Integer) dispatch(30, new Object[]{p0, p1})).intValue();
        }
        @Override
        public int checkUidSignatures(int p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(31, new Object[]{p0, p1})).intValue();
        }
        @SuppressWarnings("unchecked")
        @Override
        public java.util.List<java.lang.String> getAllPackages() throws android.os.RemoteException {
            return (java.util.List<java.lang.String>) dispatch(32, null);
        }
        @Override
        public java.lang.String[] getPackagesForUid(int p0) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(33, new Object[]{p0});
        }
        @Override
        public java.lang.String getNameForUid(int p0) throws android.os.RemoteException {
            return (java.lang.String) dispatch(34, new Object[]{p0});
        }
        @Override
        public java.lang.String[] getNamesForUids(int[] p0) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(35, new Object[]{p0});
        }
        @Override
        public int getUidForSharedUser(java.lang.String p0) throws android.os.RemoteException {
            return ((Integer) dispatch(36, new Object[]{p0})).intValue();
        }
        @Override
        public int getFlagsForUid(int p0) throws android.os.RemoteException {
            return ((Integer) dispatch(37, new Object[]{p0})).intValue();
        }
        @Override
        public int getPrivateFlagsForUid(int p0) throws android.os.RemoteException {
            return ((Integer) dispatch(38, new Object[]{p0})).intValue();
        }
        @Override
        public boolean isUidPrivileged(int p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(39, new Object[]{p0})).booleanValue();
        }
        @Override
        public java.lang.String[] getAppOpPermissionPackages(java.lang.String p0) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(40, new Object[]{p0});
        }
        @Override
        public android.content.pm.ResolveInfo resolveIntent(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ResolveInfo) dispatch(41, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ResolveInfo findPersistentPreferredActivity(android.content.Intent p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ResolveInfo) dispatch(42, new Object[]{p0, p1});
        }
        @Override
        public boolean canForwardTo(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return ((Boolean) dispatch(43, new Object[]{p0, p1, p2, p3})).booleanValue();
        }
        @Override
        public android.content.pm.ParceledListSlice queryIntentActivities(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(44, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ParceledListSlice queryIntentActivityOptions(android.content.ComponentName p0, android.content.Intent[] p1, java.lang.String[] p2, android.content.Intent p3, java.lang.String p4, int p5, int p6) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(45, new Object[]{p0, p1, p2, p3, p4, p5, p6});
        }
        @Override
        public android.content.pm.ParceledListSlice queryIntentReceivers(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(46, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ResolveInfo resolveService(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ResolveInfo) dispatch(47, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ParceledListSlice queryIntentServices(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(48, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ParceledListSlice queryIntentContentProviders(android.content.Intent p0, java.lang.String p1, int p2, int p3) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(49, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.ParceledListSlice getInstalledPackages(int p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(50, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.ParceledListSlice getPackagesHoldingPermissions(java.lang.String[] p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(51, new Object[]{p0, p1, p2});
        }
        @Override
        public android.content.pm.ParceledListSlice getInstalledApplications(int p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(52, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.ParceledListSlice getPersistentApplications(int p0) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(53, new Object[]{p0});
        }
        @Override
        public android.content.pm.ProviderInfo resolveContentProvider(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ProviderInfo) dispatch(54, new Object[]{p0, p1, p2});
        }
        @Override
        public void querySyncProviders(java.util.List<java.lang.String> p0, java.util.List<android.content.pm.ProviderInfo> p1) throws android.os.RemoteException {
            dispatch(55, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.ParceledListSlice queryContentProviders(java.lang.String p0, int p1, int p2, java.lang.String p3) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(56, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public android.content.pm.InstrumentationInfo getInstrumentationInfo(android.content.ComponentName p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.InstrumentationInfo) dispatch(57, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.ParceledListSlice queryInstrumentation(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(58, new Object[]{p0, p1});
        }
        @Override
        public void finishPackageInstall(int p0, boolean p1) throws android.os.RemoteException {
            dispatch(59, new Object[]{p0, p1});
        }
        @Override
        public void setInstallerPackageName(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(60, new Object[]{p0, p1});
        }
        @Override
        public void setApplicationCategoryHint(java.lang.String p0, int p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(61, new Object[]{p0, p1, p2});
        }
        @Override
        public void deletePackageAsUser(java.lang.String p0, int p1, android.content.pm.IPackageDeleteObserver p2, int p3, int p4) throws android.os.RemoteException {
            dispatch(62, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void deletePackageVersioned(android.content.pm.VersionedPackage p0, android.content.pm.IPackageDeleteObserver2 p1, int p2, int p3) throws android.os.RemoteException {
            dispatch(63, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public java.lang.String getInstallerPackageName(java.lang.String p0) throws android.os.RemoteException {
            return (java.lang.String) dispatch(64, new Object[]{p0});
        }
        @Override
        public void resetApplicationPreferences(int p0) throws android.os.RemoteException {
            dispatch(65, new Object[]{p0});
        }
        @Override
        public android.content.pm.ResolveInfo getLastChosenActivity(android.content.Intent p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ResolveInfo) dispatch(66, new Object[]{p0, p1, p2});
        }
        @Override
        public void setLastChosenActivity(android.content.Intent p0, java.lang.String p1, int p2, android.content.IntentFilter p3, int p4, android.content.ComponentName p5) throws android.os.RemoteException {
            dispatch(67, new Object[]{p0, p1, p2, p3, p4, p5});
        }
        @Override
        public void addPreferredActivity(android.content.IntentFilter p0, int p1, android.content.ComponentName[] p2, android.content.ComponentName p3, int p4) throws android.os.RemoteException {
            dispatch(68, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void replacePreferredActivity(android.content.IntentFilter p0, int p1, android.content.ComponentName[] p2, android.content.ComponentName p3, int p4) throws android.os.RemoteException {
            dispatch(69, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void clearPackagePreferredActivities(java.lang.String p0) throws android.os.RemoteException {
            dispatch(70, new Object[]{p0});
        }
        @Override
        public int getPreferredActivities(java.util.List<android.content.IntentFilter> p0, java.util.List<android.content.ComponentName> p1, java.lang.String p2) throws android.os.RemoteException {
            return ((Integer) dispatch(71, new Object[]{p0, p1, p2})).intValue();
        }
        @Override
        public void addPersistentPreferredActivity(android.content.IntentFilter p0, android.content.ComponentName p1, int p2) throws android.os.RemoteException {
            dispatch(72, new Object[]{p0, p1, p2});
        }
        @Override
        public void clearPackagePersistentPreferredActivities(java.lang.String p0, int p1) throws android.os.RemoteException {
            dispatch(73, new Object[]{p0, p1});
        }
        @Override
        public void addCrossProfileIntentFilter(android.content.IntentFilter p0, java.lang.String p1, int p2, int p3, int p4) throws android.os.RemoteException {
            dispatch(74, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void clearCrossProfileIntentFilters(int p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(75, new Object[]{p0, p1});
        }
        @Override
        public java.lang.String[] setPackagesSuspendedAsUser(java.lang.String[] p0, boolean p1, android.os.PersistableBundle p2, android.os.PersistableBundle p3, java.lang.String p4, java.lang.String p5, int p6) throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(76, new Object[]{p0, p1, p2, p3, p4, p5, p6});
        }
        @Override
        public boolean isPackageSuspendedForUser(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(77, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public android.os.PersistableBundle getSuspendedPackageAppExtras(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (android.os.PersistableBundle) dispatch(78, new Object[]{p0, p1});
        }
        @Override
        public byte[] getPreferredActivityBackup(int p0) throws android.os.RemoteException {
            return (byte[]) dispatch(79, new Object[]{p0});
        }
        @Override
        public void restorePreferredActivities(byte[] p0, int p1) throws android.os.RemoteException {
            dispatch(80, new Object[]{p0, p1});
        }
        @Override
        public byte[] getDefaultAppsBackup(int p0) throws android.os.RemoteException {
            return (byte[]) dispatch(81, new Object[]{p0});
        }
        @Override
        public void restoreDefaultApps(byte[] p0, int p1) throws android.os.RemoteException {
            dispatch(82, new Object[]{p0, p1});
        }
        @Override
        public byte[] getIntentFilterVerificationBackup(int p0) throws android.os.RemoteException {
            return (byte[]) dispatch(83, new Object[]{p0});
        }
        @Override
        public void restoreIntentFilterVerification(byte[] p0, int p1) throws android.os.RemoteException {
            dispatch(84, new Object[]{p0, p1});
        }
        @Override
        public byte[] getPermissionGrantBackup(int p0) throws android.os.RemoteException {
            return (byte[]) dispatch(85, new Object[]{p0});
        }
        @Override
        public void restorePermissionGrants(byte[] p0, int p1) throws android.os.RemoteException {
            dispatch(86, new Object[]{p0, p1});
        }
        @Override
        public android.content.ComponentName getHomeActivities(java.util.List<android.content.pm.ResolveInfo> p0) throws android.os.RemoteException {
            return (android.content.ComponentName) dispatch(87, new Object[]{p0});
        }
        @Override
        public void setHomeActivity(android.content.ComponentName p0, int p1) throws android.os.RemoteException {
            dispatch(88, new Object[]{p0, p1});
        }
        @Override
        public void setComponentEnabledSetting(android.content.ComponentName p0, int p1, int p2, int p3) throws android.os.RemoteException {
            dispatch(89, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public int getComponentEnabledSetting(android.content.ComponentName p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(90, new Object[]{p0, p1})).intValue();
        }
        @Override
        public void setApplicationEnabledSetting(java.lang.String p0, int p1, int p2, int p3, java.lang.String p4) throws android.os.RemoteException {
            dispatch(91, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public int getApplicationEnabledSetting(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(92, new Object[]{p0, p1})).intValue();
        }
        @Override
        public void logAppProcessStartIfNeeded(java.lang.String p0, int p1, java.lang.String p2, java.lang.String p3, int p4) throws android.os.RemoteException {
            dispatch(93, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void flushPackageRestrictionsAsUser(int p0) throws android.os.RemoteException {
            dispatch(94, new Object[]{p0});
        }
        @Override
        public void setPackageStoppedState(java.lang.String p0, boolean p1, int p2) throws android.os.RemoteException {
            dispatch(95, new Object[]{p0, p1, p2});
        }
        @Override
        public void freeStorageAndNotify(java.lang.String p0, long p1, int p2, android.content.pm.IPackageDataObserver p3) throws android.os.RemoteException {
            dispatch(96, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public void freeStorage(java.lang.String p0, long p1, int p2, android.content.IntentSender p3) throws android.os.RemoteException {
            dispatch(97, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public void deleteApplicationCacheFiles(java.lang.String p0, android.content.pm.IPackageDataObserver p1) throws android.os.RemoteException {
            dispatch(98, new Object[]{p0, p1});
        }
        @Override
        public void deleteApplicationCacheFilesAsUser(java.lang.String p0, int p1, android.content.pm.IPackageDataObserver p2) throws android.os.RemoteException {
            dispatch(99, new Object[]{p0, p1, p2});
        }
        @Override
        public void clearApplicationUserData(java.lang.String p0, android.content.pm.IPackageDataObserver p1, int p2) throws android.os.RemoteException {
            dispatch(100, new Object[]{p0, p1, p2});
        }
        @Override
        public void clearApplicationProfileData(java.lang.String p0) throws android.os.RemoteException {
            dispatch(101, new Object[]{p0});
        }
        @Override
        public void getPackageSizeInfo(java.lang.String p0, int p1, android.content.pm.IPackageStatsObserver p2) throws android.os.RemoteException {
            dispatch(102, new Object[]{p0, p1, p2});
        }
        @Override
        public java.lang.String[] getSystemSharedLibraryNames() throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(103, null);
        }
        @Override
        public android.content.pm.ParceledListSlice getSystemAvailableFeatures() throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(104, null);
        }
        @Override
        public boolean hasSystemFeature(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(105, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void enterSafeMode() throws android.os.RemoteException {
            dispatch(106, null);
        }
        @Override
        public boolean isSafeMode() throws android.os.RemoteException {
            return ((Boolean) dispatch(107, null)).booleanValue();
        }
        @Override
        public void systemReady() throws android.os.RemoteException {
            dispatch(108, null);
        }
        @Override
        public boolean hasSystemUidErrors() throws android.os.RemoteException {
            return ((Boolean) dispatch(109, null)).booleanValue();
        }
        @Override
        public void performFstrimIfNeeded() throws android.os.RemoteException {
            dispatch(110, null);
        }
        @Override
        public void updatePackagesIfNeeded() throws android.os.RemoteException {
            dispatch(111, null);
        }
        @Override
        public void notifyPackageUse(java.lang.String p0, int p1) throws android.os.RemoteException {
            dispatch(112, new Object[]{p0, p1});
        }
        @Override
        public void notifyDexLoad(java.lang.String p0, java.util.List<java.lang.String> p1, java.util.List<java.lang.String> p2, java.lang.String p3) throws android.os.RemoteException {
            dispatch(113, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public void registerDexModule(java.lang.String p0, java.lang.String p1, boolean p2, android.content.pm.IDexModuleRegisterCallback p3) throws android.os.RemoteException {
            dispatch(114, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public boolean performDexOptMode(java.lang.String p0, boolean p1, java.lang.String p2, boolean p3, boolean p4, java.lang.String p5) throws android.os.RemoteException {
            return ((Boolean) dispatch(115, new Object[]{p0, p1, p2, p3, p4, p5})).booleanValue();
        }
        @Override
        public boolean performDexOptSecondary(java.lang.String p0, java.lang.String p1, boolean p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(116, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public void dumpProfiles(java.lang.String p0) throws android.os.RemoteException {
            dispatch(117, new Object[]{p0});
        }
        @Override
        public void forceDexOpt(java.lang.String p0) throws android.os.RemoteException {
            dispatch(118, new Object[]{p0});
        }
        @Override
        public boolean runBackgroundDexoptJob(java.util.List<java.lang.String> p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(119, new Object[]{p0})).booleanValue();
        }
        @Override
        public void reconcileSecondaryDexFiles(java.lang.String p0) throws android.os.RemoteException {
            dispatch(120, new Object[]{p0});
        }
        @Override
        public android.content.pm.PackageCleanItem nextPackageToClean(android.content.pm.PackageCleanItem p0) throws android.os.RemoteException {
            return (android.content.pm.PackageCleanItem) dispatch(121, new Object[]{p0});
        }
        @Override
        public int getMoveStatus(int p0) throws android.os.RemoteException {
            return ((Integer) dispatch(122, new Object[]{p0})).intValue();
        }
        @Override
        public void registerMoveCallback(android.content.pm.IPackageMoveObserver p0) throws android.os.RemoteException {
            dispatch(123, new Object[]{p0});
        }
        @Override
        public void unregisterMoveCallback(android.content.pm.IPackageMoveObserver p0) throws android.os.RemoteException {
            dispatch(124, new Object[]{p0});
        }
        @Override
        public int movePackage(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Integer) dispatch(125, new Object[]{p0, p1})).intValue();
        }
        @Override
        public int movePrimaryStorage(java.lang.String p0) throws android.os.RemoteException {
            return ((Integer) dispatch(126, new Object[]{p0})).intValue();
        }
        @Override
        public boolean addPermissionAsync(android.content.pm.PermissionInfo p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(127, new Object[]{p0})).booleanValue();
        }
        @Override
        public boolean setInstallLocation(int p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(128, new Object[]{p0})).booleanValue();
        }
        @Override
        public int getInstallLocation() throws android.os.RemoteException {
            return ((Integer) dispatch(129, null)).intValue();
        }
        @Override
        public int installExistingPackageAsUser(java.lang.String p0, int p1, int p2, int p3) throws android.os.RemoteException {
            return ((Integer) dispatch(130, new Object[]{p0, p1, p2, p3})).intValue();
        }
        @Override
        public void verifyPendingInstall(int p0, int p1) throws android.os.RemoteException {
            dispatch(131, new Object[]{p0, p1});
        }
        @Override
        public void extendVerificationTimeout(int p0, int p1, long p2) throws android.os.RemoteException {
            dispatch(132, new Object[]{p0, p1, p2});
        }
        @Override
        public void verifyIntentFilter(int p0, int p1, java.util.List<java.lang.String> p2) throws android.os.RemoteException {
            dispatch(133, new Object[]{p0, p1, p2});
        }
        @Override
        public int getIntentVerificationStatus(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(134, new Object[]{p0, p1})).intValue();
        }
        @Override
        public boolean updateIntentVerificationStatus(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(135, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public android.content.pm.ParceledListSlice getIntentFilterVerifications(java.lang.String p0) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(136, new Object[]{p0});
        }
        @Override
        public android.content.pm.ParceledListSlice getAllIntentFilters(java.lang.String p0) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(137, new Object[]{p0});
        }
        @Override
        public boolean setDefaultBrowserPackageName(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(138, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public java.lang.String getDefaultBrowserPackageName(int p0) throws android.os.RemoteException {
            return (java.lang.String) dispatch(139, new Object[]{p0});
        }
        @Override
        public android.content.pm.VerifierDeviceIdentity getVerifierDeviceIdentity() throws android.os.RemoteException {
            return (android.content.pm.VerifierDeviceIdentity) dispatch(140, null);
        }
        @Override
        public boolean isFirstBoot() throws android.os.RemoteException {
            return ((Boolean) dispatch(141, null)).booleanValue();
        }
        @Override
        public boolean isOnlyCoreApps() throws android.os.RemoteException {
            return ((Boolean) dispatch(142, null)).booleanValue();
        }
        @Override
        public boolean isUpgrade() throws android.os.RemoteException {
            return ((Boolean) dispatch(143, null)).booleanValue();
        }
        @Override
        public void setPermissionEnforced(java.lang.String p0, boolean p1) throws android.os.RemoteException {
            dispatch(144, new Object[]{p0, p1});
        }
        @Override
        public boolean isPermissionEnforced(java.lang.String p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(145, new Object[]{p0})).booleanValue();
        }
        @Override
        public boolean isStorageLow() throws android.os.RemoteException {
            return ((Boolean) dispatch(146, null)).booleanValue();
        }
        @Override
        public boolean setApplicationHiddenSettingAsUser(java.lang.String p0, boolean p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(147, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public boolean getApplicationHiddenSettingAsUser(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(148, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void setSystemAppHiddenUntilInstalled(java.lang.String p0, boolean p1) throws android.os.RemoteException {
            dispatch(149, new Object[]{p0, p1});
        }
        @Override
        public boolean setSystemAppInstallState(java.lang.String p0, boolean p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(150, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public android.content.pm.IPackageInstaller getPackageInstaller() throws android.os.RemoteException {
            return (android.content.pm.IPackageInstaller) dispatch(151, null);
        }
        @Override
        public boolean setBlockUninstallForUser(java.lang.String p0, boolean p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(152, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public boolean getBlockUninstallForUser(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(153, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public android.content.pm.KeySet getKeySetByAlias(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            return (android.content.pm.KeySet) dispatch(154, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.KeySet getSigningKeySet(java.lang.String p0) throws android.os.RemoteException {
            return (android.content.pm.KeySet) dispatch(155, new Object[]{p0});
        }
        @Override
        public boolean isPackageSignedByKeySet(java.lang.String p0, android.content.pm.KeySet p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(156, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public boolean isPackageSignedByKeySetExactly(java.lang.String p0, android.content.pm.KeySet p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(157, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void addOnPermissionsChangeListener(android.content.pm.IOnPermissionsChangeListener p0) throws android.os.RemoteException {
            dispatch(158, new Object[]{p0});
        }
        @Override
        public void removeOnPermissionsChangeListener(android.content.pm.IOnPermissionsChangeListener p0) throws android.os.RemoteException {
            dispatch(159, new Object[]{p0});
        }
        @Override
        public void grantDefaultPermissionsToEnabledCarrierApps(java.lang.String[] p0, int p1) throws android.os.RemoteException {
            dispatch(160, new Object[]{p0, p1});
        }
        @Override
        public void grantDefaultPermissionsToEnabledImsServices(java.lang.String[] p0, int p1) throws android.os.RemoteException {
            dispatch(161, new Object[]{p0, p1});
        }
        @Override
        public void grantDefaultPermissionsToEnabledTelephonyDataServices(java.lang.String[] p0, int p1) throws android.os.RemoteException {
            dispatch(162, new Object[]{p0, p1});
        }
        @Override
        public void revokeDefaultPermissionsFromDisabledTelephonyDataServices(java.lang.String[] p0, int p1) throws android.os.RemoteException {
            dispatch(163, new Object[]{p0, p1});
        }
        @Override
        public void grantDefaultPermissionsToActiveLuiApp(java.lang.String p0, int p1) throws android.os.RemoteException {
            dispatch(164, new Object[]{p0, p1});
        }
        @Override
        public void revokeDefaultPermissionsFromLuiApps(java.lang.String[] p0, int p1) throws android.os.RemoteException {
            dispatch(165, new Object[]{p0, p1});
        }
        @Override
        public boolean isPermissionRevokedByPolicy(java.lang.String p0, java.lang.String p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(166, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public java.lang.String getPermissionControllerPackageName() throws android.os.RemoteException {
            return (java.lang.String) dispatch(167, null);
        }
        @Override
        public android.content.pm.ParceledListSlice getInstantApps(int p0) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(168, new Object[]{p0});
        }
        @Override
        public byte[] getInstantAppCookie(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (byte[]) dispatch(169, new Object[]{p0, p1});
        }
        @Override
        public boolean setInstantAppCookie(java.lang.String p0, byte[] p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(170, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public android.graphics.Bitmap getInstantAppIcon(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (android.graphics.Bitmap) dispatch(171, new Object[]{p0, p1});
        }
        @Override
        public boolean isInstantApp(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(172, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public boolean setRequiredForSystemUser(java.lang.String p0, boolean p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(173, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void setUpdateAvailable(java.lang.String p0, boolean p1) throws android.os.RemoteException {
            dispatch(174, new Object[]{p0, p1});
        }
        @Override
        public java.lang.String getServicesSystemSharedLibraryPackageName() throws android.os.RemoteException {
            return (java.lang.String) dispatch(175, null);
        }
        @Override
        public java.lang.String getSharedSystemSharedLibraryPackageName() throws android.os.RemoteException {
            return (java.lang.String) dispatch(176, null);
        }
        @Override
        public android.content.pm.ChangedPackages getChangedPackages(int p0, int p1) throws android.os.RemoteException {
            return (android.content.pm.ChangedPackages) dispatch(177, new Object[]{p0, p1});
        }
        @Override
        public boolean isPackageDeviceAdminOnAnyUser(java.lang.String p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(178, new Object[]{p0})).booleanValue();
        }
        @Override
        public int getInstallReason(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Integer) dispatch(179, new Object[]{p0, p1})).intValue();
        }
        @Override
        public android.content.pm.ParceledListSlice getSharedLibraries(java.lang.String p0, int p1, int p2) throws android.os.RemoteException {
            return (android.content.pm.ParceledListSlice) dispatch(180, new Object[]{p0, p1, p2});
        }
        @Override
        public boolean canRequestPackageInstalls(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(181, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void deletePreloadsFileCache() throws android.os.RemoteException {
            dispatch(182, null);
        }
        @Override
        public android.content.ComponentName getInstantAppResolverComponent() throws android.os.RemoteException {
            return (android.content.ComponentName) dispatch(183, null);
        }
        @Override
        public android.content.ComponentName getInstantAppResolverSettingsComponent() throws android.os.RemoteException {
            return (android.content.ComponentName) dispatch(184, null);
        }
        @Override
        public android.content.ComponentName getInstantAppInstallerComponent() throws android.os.RemoteException {
            return (android.content.ComponentName) dispatch(185, null);
        }
        @Override
        public java.lang.String getInstantAppAndroidId(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (java.lang.String) dispatch(186, new Object[]{p0, p1});
        }
        @Override
        public android.content.pm.dex.IArtManager getArtManager() throws android.os.RemoteException {
            return (android.content.pm.dex.IArtManager) dispatch(187, null);
        }
        @Override
        public void setHarmfulAppWarning(java.lang.String p0, java.lang.CharSequence p1, int p2) throws android.os.RemoteException {
            dispatch(188, new Object[]{p0, p1, p2});
        }
        @Override
        public java.lang.CharSequence getHarmfulAppWarning(java.lang.String p0, int p1) throws android.os.RemoteException {
            return (java.lang.CharSequence) dispatch(189, new Object[]{p0, p1});
        }
        @Override
        public boolean hasSigningCertificate(java.lang.String p0, byte[] p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(190, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public boolean hasUidSigningCertificate(int p0, byte[] p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(191, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public java.lang.String getSystemTextClassifierPackageName() throws android.os.RemoteException {
            return (java.lang.String) dispatch(192, null);
        }
        @Override
        public boolean isPackageStateProtected(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(193, new Object[]{p0, p1})).booleanValue();
        }
    }
}
