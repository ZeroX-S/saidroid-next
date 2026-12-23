#!/usr/bin/env python3
"""Verify SdGmsPolicy allowlist isolation, SdDeviceIdle GMS exemption, and SdAccounts persistence."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[3]

BINDER_SHIM = r'''
package android.os;
import java.io.FileDescriptor;
public class Binder implements IBinder {
    private IInterface owner;
    private String descriptor;
    public Binder() {}
    public static int getCallingUid() { return 10000; }
    public static int getCallingPid() { return 1234; }
    public static long clearCallingIdentity() { return 0L; }
    public static void restoreCallingIdentity(long token) {}
    public void attachInterface(IInterface owner, String descriptor) {
        this.owner = owner;
        this.descriptor = descriptor;
    }
    public String getInterfaceDescriptor() { return descriptor; }
    public IInterface queryLocalInterface(String d) {
        return this.descriptor != null && this.descriptor.equals(d) ? owner : null;
    }
    public boolean pingBinder() { return true; }
    public boolean isBinderAlive() { return true; }
    public void dump(FileDescriptor fd, String[] args) {}
    public void dumpAsync(FileDescriptor fd, String[] args) {}
    public void shellCommand(FileDescriptor in, FileDescriptor out, FileDescriptor err,
                             String[] args, ShellCallback cb, ResultReceiver rr) {}
    public boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return false;
    }
    public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException {}
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) { return true; }
}
'''

PROCESS_SHIM = r'''
package android.os;
public class Process {
    public static int myUid() { return 10000; }
    public static int myPid() { return 1234; }
}
'''

DRIVER = r'''
import android.accounts.Account;
import android.accounts.IAccountManager;
import android.content.pm.ApplicationInfo;
import android.content.pm.Signature;
import android.os.Bundle;
import android.os.IDeviceIdleController;
import java.io.File;

public final class GmsPolicyDriver {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
        String mode = args[0];
        if ("gms".equals(mode)) {
            // 1. Strict 3-package allowlist
            check(SdGmsPolicy.isGmsPackage("com.google.android.gms"), "gms allowlisted");
            check(SdGmsPolicy.isGmsPackage("com.google.android.gsf"), "gsf allowlisted");
            check(SdGmsPolicy.isGmsPackage("com.android.vending"), "vending allowlisted");
            check(!SdGmsPolicy.isGmsPackage("com.example.ordinary"), "ordinary app not allowlisted");
            check(!SdGmsPolicy.isGmsPackage("com.google.android.gms.fake"), "prefix spoof not allowlisted");

            // 2. System flags and freeze/power-save exemptions
            int gmsFlags = SdGmsPolicy.extraAppFlags("com.google.android.gms");
            check((gmsFlags & ApplicationInfo.FLAG_SYSTEM) != 0, "gms FLAG_SYSTEM");
            check((gmsFlags & ApplicationInfo.FLAG_UPDATED_SYSTEM_APP) != 0, "gms FLAG_UPDATED_SYSTEM_APP");
            check(SdGmsPolicy.extraAppFlags("com.example.ordinary") == 0, "ordinary app extraAppFlags=0");
            check(SdGmsPolicy.isUnfreezable("com.google.android.gms"), "gms unfreezable");
            check(!SdGmsPolicy.isUnfreezable("com.android.vending"), "vending remains freezable");
            check(!SdGmsPolicy.isUnfreezable("com.example.ordinary"), "ordinary app freezable");

            // 3. Signature spoofing presentation strictly scoped to allowlisted packages
            String hex = "30820122300d06092a864886f70d01010105000382010f00";
            Signature[] gmsSigs = SdGmsPolicy.spoofedSignaturesFromHex("com.google.android.gms", hex);
            check(gmsSigs != null && gmsSigs.length == 1, "gms valid hex signature spoof works");
            check(SdGmsPolicy.spoofedSignaturesFromHex("com.example.ordinary", hex) == null,
                    "ordinary app denied signature spoof");
            check(SdGmsPolicy.spoofedSignaturesFromHex("com.google.android.gms", "not-hex!!") == null,
                    "invalid hex rejected");

            // 4. SdDeviceIdleController power-save exemption for GMS
            IDeviceIdleController idle = IDeviceIdleController.Stub.asInterface(SdDeviceIdle.binder());
            check(idle != null, "SdDeviceIdle binder non-null");
            check(idle.isPowerSaveWhitelistApp("com.google.android.gms"), "gms power-save whitelisted");
            check(idle.isPowerSaveWhitelistApp("com.android.vending"), "vending power-save whitelisted");
            check(!idle.isPowerSaveWhitelistApp("com.example.ordinary"), "ordinary app not power-save whitelisted");

            // 5. SdAccounts: GMS adds account -> persisted in shared accounts.json & private secrets
            IAccountManager am = IAccountManager.Stub.asInterface(SdAccounts.binder());
            check(am != null, "SdAccounts binder non-null");
            Account acc = new Account("alice@gmail.com", "com.google");
            Bundle ud = new Bundle();
            ud.putString("gaia_id", "123456");
            check(am.addAccountExplicitly(acc, "secret-token-pw", ud), "gms addAccountExplicitly");
            am.setAuthToken(acc, "oauth2:profile", "ya29.test-token");
            check("secret-token-pw".equals(am.getPassword(acc)), "owner reads own password");
            check("123456".equals(am.getUserData(acc, "gaia_id")), "owner reads own userData");
            check("ya29.test-token".equals(am.peekAuthToken(acc, "oauth2:profile")), "owner peeks own authToken");
            Account[] list = am.getAccounts("com.google", "com.google.android.gms");
            check(list != null && list.length == 1 && "alice@gmail.com".equals(list[0].name),
                    "gms lists persisted account");

            File sharedFile = new File(System.getProperty("saildroid.accounts.dir"), "accounts.json");
            check(sharedFile.isFile(), "shared accounts.json persisted");
            String sharedText = new String(java.nio.file.Files.readAllBytes(sharedFile.toPath()), "UTF-8");
            check(sharedText.contains("alice@gmail.com"), "shared index contains public account name");
            check(!sharedText.contains("secret-token-pw") && !sharedText.contains("ya29.test-token"),
                    "shared index MUST NOT leak passwords or authTokens");
            System.out.println("GMS_POLICY_PHASE1=PASS");
        } else if ("client".equals(mode)) {
            // Non-GMS client process: cannot read GMS private password/tokens
            IAccountManager am = IAccountManager.Stub.asInterface(SdAccounts.binder());
            Account acc = new Account("alice@gmail.com", "com.google");
            boolean pwDenied = false;
            try {
                pwDenied = (am.getPassword(acc) == null);
            } catch (SecurityException expected) {
                pwDenied = true;
            }
            check(pwDenied, "client denied reading GMS password");
            boolean tokDenied = false;
            try {
                tokDenied = (am.peekAuthToken(acc, "oauth2:profile") == null);
            } catch (SecurityException expected) {
                tokDenied = true;
            }
            check(tokDenied, "client denied peeking GMS authToken");
            System.out.println("GMS_POLICY_PHASE2=PASS");
        }
    }
}
'''


def resolve_java_bin() -> Path:
    java_home = os.environ.get('JAVA_HOME')
    if java_home and (Path(java_home) / 'bin/javac').is_file():
        return Path(java_home) / 'bin'
    javac = shutil.which('javac')
    if not javac:
        raise SystemExit('ERROR: javac not found')
    return Path(javac).resolve().parents[1] / 'bin'


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--framework', type=Path, default=REPO / 'build/inputs/android-all-9-robolectric-4913185-2.jar')
    p.add_argument('--classes', type=Path, required=True)
    args = p.parse_args()

    java_bin = resolve_java_bin()
    with tempfile.TemporaryDirectory(prefix='sd-gms-policy-') as tmp:
        work = Path(tmp)
        shim_src = work / 'shims/android/os'
        shim_cls = work / 'shim-cls'
        test_cls = work / 'test-cls'
        for d in (shim_src, shim_cls, test_cls):
            d.mkdir(parents=True, exist_ok=True)
        (shim_src / 'Binder.java').write_text(BINDER_SHIM, encoding='utf-8')
        (shim_src / 'Process.java').write_text(PROCESS_SHIM, encoding='utf-8')
        subprocess.run([
            str(java_bin / 'javac'), '--release', '8', '-cp', str(args.framework),
            '-d', str(shim_cls),
            str(shim_src / 'Binder.java'), str(shim_src / 'Process.java'),
        ], check=True)

        driver_src = work / 'GmsPolicyDriver.java'
        driver_src.write_text(DRIVER, encoding='utf-8')
        cp = os.pathsep.join([str(shim_cls), str(args.classes), str(args.framework)])
        subprocess.run([
            str(java_bin / 'javac'), '--release', '8', '-cp', cp,
            '-d', str(test_cls), str(driver_src),
        ], check=True)

        acct_dir = work / 'accounts'
        gms_data = work / 'gms-data'
        client_data = work / 'client-data'
        for d in (acct_dir, gms_data, client_data):
            d.mkdir(parents=True, exist_ok=True)

        run_cp = os.pathsep.join([str(test_cls), str(shim_cls), str(args.classes), str(args.framework)])
        subprocess.run([
            str(java_bin / 'java'),
            f'-Dsaidroid.package=com.google.android.gms',
            f'-Dsaidroid.data={gms_data}',
            f'-Dsaildroid.accounts.dir={acct_dir}',
            '-cp', run_cp, 'GmsPolicyDriver', 'gms',
        ], check=True)
        subprocess.run([
            str(java_bin / 'java'),
            f'-Dsaidroid.package=com.example.ordinary',
            f'-Dsaidroid.data={client_data}',
            f'-Dsaildroid.accounts.dir={acct_dir}',
            '-cp', run_cp, 'GmsPolicyDriver', 'client',
        ], check=True)

    print('GMS_POLICY_AND_ACCOUNTS=PASS|allowlist=ok|spoof=ok|device_idle=ok|accounts_isolation=ok')


if __name__ == '__main__':
    main()
