#!/usr/bin/env python3
"""Verify API 28 SdKeystoreService + libsdkeystore.so Keymaster2 contracts."""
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
    public static int testCallingUid = 10000;
    private IInterface owner;
    private String descriptor;
    public Binder() {}
    public static int getCallingUid() { return testCallingUid; }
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
        return onTransact(code, data, reply, flags);
    }
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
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

PARCEL_SHIM = r'''
package android.os;
import java.util.ArrayList;
public final class Parcel {
    private final ArrayList<Object> items = new ArrayList<Object>();
    private int pos = 0;
    public static Parcel obtain() { return new Parcel(); }
    public void recycle() { items.clear(); pos = 0; }
    public void setDataPosition(int p) { pos = p; }
    public void writeInt(int v) { items.add(Integer.valueOf(v)); }
    public int readInt() { return ((Integer) items.get(pos++)).intValue(); }
    public void writeLong(long v) { items.add(Long.valueOf(v)); }
    public long readLong() { return ((Long) items.get(pos++)).longValue(); }
    public void writeByteArray(byte[] b) { items.add(b == null ? null : b.clone()); }
    public byte[] createByteArray() {
        byte[] b = (byte[]) items.get(pos++);
        return b == null ? null : b.clone();
    }
    public void writeString(String s) { items.add(s); }
    public String readString() { return (String) items.get(pos++); }
}
'''

TEST_HARNESS = r'''
import android.os.Binder;
import android.os.IBinder;
import android.security.IKeystoreService;
import android.security.KeyStore;
import android.security.keymaster.ExportResult;
import android.security.keymaster.KeyCharacteristics;
import android.security.keymaster.KeymasterArguments;
import android.security.keymaster.KeymasterCertificateChain;
import android.security.keymaster.KeymasterDefs;
import android.security.keymaster.OperationResult;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.security.KeyFactory;
import java.security.PublicKey;
import java.security.Signature;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.security.spec.X509EncodedKeySpec;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;

public final class KeystoreContractDriver {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    private static byte[] concat(byte[] a, byte[] b) {
        int al = a == null ? 0 : a.length;
        int bl = b == null ? 0 : b.length;
        byte[] out = new byte[al + bl];
        if (al > 0) System.arraycopy(a, 0, out, 0, al);
        if (bl > 0) System.arraycopy(b, 0, out, al, bl);
        return out;
    }

    public static void main(String[] args) throws Exception {
        String mode = args[0];
        IKeystoreService ks = IKeystoreService.Stub.asInterface(SdKeystoreService.binder());
        check(ks != null, "binder interface non-null");
        check(ks.getState(0) == KeyStore.NO_ERROR, "state unlocked");

        if ("full".equals(mode)) {
            // 1. Value insert / get / exist / list (prefix stripped) / del / UID isolation
            check(ks.isEmpty(0) == 1, "initially empty");
            byte[] cert = "TEST-CERT-BLOB-12345".getBytes("UTF-8");
            check(ks.insert("USRCERT_alpha", cert, KeyStore.UID_SELF, 0) == KeyStore.NO_ERROR, "insert value");
            check(ks.exist("USRCERT_alpha", KeyStore.UID_SELF) == KeyStore.NO_ERROR, "exist value");
            check(Arrays.equals(cert, ks.get("USRCERT_alpha", KeyStore.UID_SELF)), "get value matches");
            String[] listed = ks.list("USRCERT_", KeyStore.UID_SELF);
            check(listed != null && listed.length == 1 && "alpha".equals(listed[0]),
                    "list strips prefix: " + Arrays.toString(listed));
            check(ks.insert("USRCERT_bad", cert, 99999, 0) == KeyStore.PERMISSION_DENIED, "foreign uid denied");
            check(ks.get("USRCERT_alpha", 99999) == null, "foreign uid get denied");
            check(ks.isEmpty(0) == 0, "non-empty after insert");

            // 2. AES-256-GCM encrypt + decrypt + tamper rejection
            KeymasterArguments aesArgs = new KeymasterArguments();
            aesArgs.addEnum(KeymasterDefs.KM_TAG_ALGORITHM, KeymasterDefs.KM_ALGORITHM_AES);
            aesArgs.addUnsignedInt(KeymasterDefs.KM_TAG_KEY_SIZE, 256);
            aesArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_ENCRYPT);
            aesArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_DECRYPT);
            aesArgs.addEnum(KeymasterDefs.KM_TAG_BLOCK_MODE, KeymasterDefs.KM_MODE_GCM);
            aesArgs.addEnum(KeymasterDefs.KM_TAG_PADDING, KeymasterDefs.KM_PAD_NONE);
            aesArgs.addUnsignedInt(KeymasterDefs.KM_TAG_MIN_MAC_LENGTH, 128);
            aesArgs.addBoolean(KeymasterDefs.KM_TAG_NO_AUTH_REQUIRED);

            KeyCharacteristics kc = new KeyCharacteristics();
            check(ks.generateKey("USRPKEY_aes_gcm", aesArgs, null, KeyStore.UID_SELF, 0, kc) == KeyStore.NO_ERROR,
                    "generate AES-256-GCM key");
            check(ks.generateKey("USRPKEY_sb", aesArgs, null, KeyStore.UID_SELF, KeyStore.FLAG_STRONGBOX, kc)
                    == KeyStore.HARDWARE_TYPE_UNAVAILABLE, "strongbox refused honestly");

            byte[] aad = "header-aad".getBytes("UTF-8");
            byte[] plain = "SailDroid AndroidKeyStore AES-GCM payload!".getBytes("UTF-8");
            KeymasterArguments encParams = new KeymasterArguments();
            encParams.addEnum(KeymasterDefs.KM_TAG_BLOCK_MODE, KeymasterDefs.KM_MODE_GCM);
            encParams.addEnum(KeymasterDefs.KM_TAG_PADDING, KeymasterDefs.KM_PAD_NONE);
            encParams.addUnsignedInt(KeymasterDefs.KM_TAG_MAC_LENGTH, 128);

            IBinder appTok = new Binder();
            OperationResult br = ks.begin(appTok, "USRPKEY_aes_gcm", KeymasterDefs.KM_PURPOSE_ENCRYPT,
                    true, encParams, null, KeyStore.UID_SELF);
            check(br.resultCode == KeyStore.NO_ERROR && br.token != null, "begin AES-GCM enc: " + br.resultCode);
            byte[] iv = br.outParams.getBytes(KeymasterDefs.KM_TAG_NONCE, null);
            check(iv != null && iv.length == 12, "generated 12-byte GCM IV");

            KeymasterArguments aadArgs = new KeymasterArguments();
            aadArgs.addBytes(KeymasterDefs.KM_TAG_ASSOCIATED_DATA, aad);
            OperationResult ur = ks.update(br.token, aadArgs, plain);
            check(ur.resultCode == KeyStore.NO_ERROR, "update AES-GCM enc: " + ur.resultCode);
            OperationResult fr = ks.finish(br.token, null, null, null);
            check(fr.resultCode == KeyStore.NO_ERROR, "finish AES-GCM enc: " + fr.resultCode);
            byte[] ct = concat(ur.output, fr.output);
            check(ct.length == plain.length + 16, "GCM ciphertext+tag len=" + ct.length);

            // Decrypt with matching IV + AAD
            KeymasterArguments decParams = new KeymasterArguments();
            decParams.addEnum(KeymasterDefs.KM_TAG_BLOCK_MODE, KeymasterDefs.KM_MODE_GCM);
            decParams.addEnum(KeymasterDefs.KM_TAG_PADDING, KeymasterDefs.KM_PAD_NONE);
            decParams.addUnsignedInt(KeymasterDefs.KM_TAG_MAC_LENGTH, 128);
            decParams.addBytes(KeymasterDefs.KM_TAG_NONCE, iv);
            OperationResult dbr = ks.begin(appTok, "USRPKEY_aes_gcm", KeymasterDefs.KM_PURPOSE_DECRYPT,
                    true, decParams, null, KeyStore.UID_SELF);
            check(dbr.resultCode == KeyStore.NO_ERROR, "begin AES-GCM dec: " + dbr.resultCode);
            OperationResult dur = ks.update(dbr.token, aadArgs, ct);
            check(dur.resultCode == KeyStore.NO_ERROR, "update AES-GCM dec: " + dur.resultCode);
            OperationResult dfr = ks.finish(dbr.token, null, null, null);
            check(dfr.resultCode == KeyStore.NO_ERROR, "finish AES-GCM dec: " + dfr.resultCode);
            check(Arrays.equals(plain, concat(dur.output, dfr.output)), "AES-GCM decrypted plaintext matches");

            // Tampered ciphertext MUST fail verification
            byte[] tampered = ct.clone();
            tampered[0] ^= 0x01;
            OperationResult tbr = ks.begin(appTok, "USRPKEY_aes_gcm", KeymasterDefs.KM_PURPOSE_DECRYPT,
                    true, decParams, null, KeyStore.UID_SELF);
            check(tbr.resultCode == KeyStore.NO_ERROR, "begin tampered dec");
            ks.update(tbr.token, aadArgs, tampered);
            OperationResult tfr = ks.finish(tbr.token, null, null, null);
            check(tfr.resultCode == KeymasterDefs.KM_ERROR_VERIFICATION_FAILED,
                    "tampered GCM rejected with VERIFICATION_FAILED, got " + tfr.resultCode);

            // 3. HMAC-SHA256 sign + verify
            KeymasterArguments hmacArgs = new KeymasterArguments();
            hmacArgs.addEnum(KeymasterDefs.KM_TAG_ALGORITHM, KeymasterDefs.KM_ALGORITHM_HMAC);
            hmacArgs.addUnsignedInt(KeymasterDefs.KM_TAG_KEY_SIZE, 256);
            hmacArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_SIGN);
            hmacArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_VERIFY);
            hmacArgs.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            hmacArgs.addUnsignedInt(KeymasterDefs.KM_TAG_MIN_MAC_LENGTH, 128);
            hmacArgs.addBoolean(KeymasterDefs.KM_TAG_NO_AUTH_REQUIRED);
            check(ks.generateKey("USRPKEY_hmac", hmacArgs, null, KeyStore.UID_SELF, 0, kc) == KeyStore.NO_ERROR,
                    "generate HMAC-SHA256");

            KeymasterArguments macSign = new KeymasterArguments();
            macSign.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            macSign.addUnsignedInt(KeymasterDefs.KM_TAG_MAC_LENGTH, 256);
            OperationResult hbr = ks.begin(appTok, "USRPKEY_hmac", KeymasterDefs.KM_PURPOSE_SIGN,
                    true, macSign, null, KeyStore.UID_SELF);
            check(hbr.resultCode == KeyStore.NO_ERROR, "begin HMAC sign");
            ks.update(hbr.token, null, plain);
            OperationResult hfr = ks.finish(hbr.token, null, null, null);
            check(hfr.resultCode == KeyStore.NO_ERROR && hfr.output != null && hfr.output.length == 32,
                    "HMAC-SHA256 tag 32 bytes");

            KeymasterArguments macVer = new KeymasterArguments();
            macVer.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            OperationResult hvbr = ks.begin(appTok, "USRPKEY_hmac", KeymasterDefs.KM_PURPOSE_VERIFY,
                    true, macVer, null, KeyStore.UID_SELF);
            check(hvbr.resultCode == KeyStore.NO_ERROR, "begin HMAC verify");
            ks.update(hvbr.token, null, plain);
            OperationResult hvfr = ks.finish(hvbr.token, null, hfr.output, null);
            check(hvfr.resultCode == KeyStore.NO_ERROR, "HMAC verify ok");

            // 4. EC P-256 ECDSA sign + export public key + verify with standard JCA
            KeymasterArguments ecArgs = new KeymasterArguments();
            ecArgs.addEnum(KeymasterDefs.KM_TAG_ALGORITHM, KeymasterDefs.KM_ALGORITHM_EC);
            ecArgs.addUnsignedInt(KeymasterDefs.KM_TAG_KEY_SIZE, 256);
            ecArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_SIGN);
            ecArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_VERIFY);
            ecArgs.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            ecArgs.addBoolean(KeymasterDefs.KM_TAG_NO_AUTH_REQUIRED);
            check(ks.generateKey("USRPKEY_ec256", ecArgs, null, KeyStore.UID_SELF, 0, kc) == KeyStore.NO_ERROR,
                    "generate EC-256");

            ExportResult ecPub = ks.exportKey("USRPKEY_ec256", KeymasterDefs.KM_KEY_FORMAT_X509, null, null, KeyStore.UID_SELF);
            check(ecPub.resultCode == KeyStore.NO_ERROR && ecPub.exportData != null && ecPub.exportData.length > 32,
                    "export EC-256 X509 pubkey: " + ecPub.resultCode);
            KeymasterArguments sigParams = new KeymasterArguments();
            sigParams.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            OperationResult ebr = ks.begin(appTok, "USRPKEY_ec256", KeymasterDefs.KM_PURPOSE_SIGN,
                    true, sigParams, null, KeyStore.UID_SELF);
            check(ebr.resultCode == KeyStore.NO_ERROR, "begin ECDSA sign");
            ks.update(ebr.token, null, plain);
            OperationResult efr = ks.finish(ebr.token, null, null, null);
            check(efr.resultCode == KeyStore.NO_ERROR && efr.output != null && efr.output.length > 0, "ECDSA sig produced");

            PublicKey jcaEcPub = KeyFactory.getInstance("EC").generatePublic(new X509EncodedKeySpec(ecPub.exportData));
            Signature ecVer = Signature.getInstance("SHA256withECDSA");
            ecVer.initVerify(jcaEcPub);
            ecVer.update(plain);
            check(ecVer.verify(efr.output), "JCA verified ECDSA signature");

            // 4b. Default non-TEE production contract: is_hardware_backed == 0 and attestKey
            // honestly returns KM_ERROR_UNIMPLEMENTED (-100); opt-in software attestation mode
            // verifies the full Key Attestation v3 DER + AOSP 3-certificate chain.
            check(ks.is_hardware_backed("EC") == 0, "software keystore must report is_hardware_backed=0");
            byte[] challenge = "saildroid-attest-challenge-2026".getBytes("UTF-8");
            KeymasterArguments attParams = new KeymasterArguments();
            attParams.addBytes(KeymasterDefs.KM_TAG_ATTESTATION_CHALLENGE, challenge);
            check(ks.attestKey("USRPKEY_ec256", attParams, new KeymasterCertificateChain())
                    == KeymasterDefs.KM_ERROR_UNIMPLEMENTED,
                    "default non-TEE attestKey must return KM_ERROR_UNIMPLEMENTED (-100)");
            check(ks.attestDeviceIds(attParams, new KeymasterCertificateChain())
                    == KeyStore.CANNOT_ATTEST_IDS,
                    "attestDeviceIds must return CANNOT_ATTEST_IDS");

            System.setProperty("saildroid.keystore.software_attestation", "true");
            KeymasterCertificateChain chain = new KeymasterCertificateChain();
            int attRc = ks.attestKey("USRPKEY_ec256", attParams, chain);
            check(attRc == KeyStore.NO_ERROR, "opt-in software attestKey rc=" + attRc);
            List<byte[]> rawCerts = chain.getCertificates();
            check(rawCerts != null && rawCerts.size() == 3,
                    "attestKey returned 3-cert AOSP chain: " + (rawCerts == null ? 0 : rawCerts.size()));
            CertificateFactory cf = CertificateFactory.getInstance("X.509");
            X509Certificate leafCert = (X509Certificate) cf.generateCertificate(new ByteArrayInputStream(rawCerts.get(0)));
            X509Certificate interCert = (X509Certificate) cf.generateCertificate(new ByteArrayInputStream(rawCerts.get(1)));
            X509Certificate rootCert = (X509Certificate) cf.generateCertificate(new ByteArrayInputStream(rawCerts.get(2)));
            leafCert.verify(interCert.getPublicKey());
            interCert.verify(rootCert.getPublicKey());
            rootCert.verify(rootCert.getPublicKey());
            check(interCert.getSubjectX500Principal().getName().contains("Android Keystore Software Attestation Intermediate"),
                    "EC intermediate subject: " + interCert.getSubjectX500Principal());
            check(rootCert.getSubjectX500Principal().getName().contains("Android Keystore Software Attestation Root"),
                    "EC root subject: " + rootCert.getSubjectX500Principal());
            byte[] attExt = leafCert.getExtensionValue("1.3.6.1.4.1.11129.2.1.17");
            check(attExt != null && attExt.length > challenge.length, "Key Attestation v3 OID present on leaf cert");
            check(leafCert.getKeyUsage() != null && leafCert.getKeyUsage()[0],
                    "Attested signing leaf must carry digitalSignature KeyUsage");
            check(containsSubarray(attExt, new byte[]{(byte) 0xaa, 0x03, 0x02, 0x01, 0x01}),
                    "EC-256 attestation record must embed [10] ecCurve = P_256 (1)");
            boolean foundChallenge = false;
            for (int i = 0; i <= attExt.length - challenge.length; i++) {
                boolean match = true;
                for (int j = 0; j < challenge.length; j++) {
                    if (attExt[i + j] != challenge[j]) { match = false; break; }
                }
                if (match) { foundChallenge = true; break; }
            }
            check(foundChallenge, "Attestation extension embeds exact KM_TAG_ATTESTATION_CHALLENGE");

            // Device ID attestation must honestly return CANNOT_ATTEST_IDS (-66) on software Keymaster
            KeymasterArguments idAttParams = new KeymasterArguments();
            idAttParams.addBytes(KeymasterDefs.KM_TAG_ATTESTATION_CHALLENGE, challenge);
            idAttParams.addBytes(KeymasterDefs.KM_BYTES | 710, "google".getBytes("UTF-8"));
            check(ks.attestKey("USRPKEY_ec256", idAttParams, new KeymasterCertificateChain())
                    == KeyStore.CANNOT_ATTEST_IDS,
                    "Device ID attestation must return CANNOT_ATTEST_IDS");

            // 5. RSA-2048 sign + export pubkey + JCA verify
            KeymasterArguments rsaArgs = new KeymasterArguments();
            rsaArgs.addEnum(KeymasterDefs.KM_TAG_ALGORITHM, KeymasterDefs.KM_ALGORITHM_RSA);
            rsaArgs.addUnsignedInt(KeymasterDefs.KM_TAG_KEY_SIZE, 2048);
            rsaArgs.addUnsignedLong(KeymasterDefs.KM_TAG_RSA_PUBLIC_EXPONENT, java.math.BigInteger.valueOf(65537));
            rsaArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_SIGN);
            rsaArgs.addEnum(KeymasterDefs.KM_TAG_PURPOSE, KeymasterDefs.KM_PURPOSE_VERIFY);
            rsaArgs.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            rsaArgs.addEnum(KeymasterDefs.KM_TAG_PADDING, KeymasterDefs.KM_PAD_RSA_PKCS1_1_5_SIGN);
            rsaArgs.addBoolean(KeymasterDefs.KM_TAG_NO_AUTH_REQUIRED);
            check(ks.generateKey("USRPKEY_rsa2048", rsaArgs, null, KeyStore.UID_SELF, 0, kc) == KeyStore.NO_ERROR,
                    "generate RSA-2048");

            ExportResult rsaPub = ks.exportKey("USRPKEY_rsa2048", KeymasterDefs.KM_KEY_FORMAT_X509, null, null, KeyStore.UID_SELF);
            check(rsaPub.resultCode == KeyStore.NO_ERROR && rsaPub.exportData != null, "export RSA X509 pubkey");
            KeymasterArguments rsaSignParams = new KeymasterArguments();
            rsaSignParams.addEnum(KeymasterDefs.KM_TAG_DIGEST, KeymasterDefs.KM_DIGEST_SHA_2_256);
            rsaSignParams.addEnum(KeymasterDefs.KM_TAG_PADDING, KeymasterDefs.KM_PAD_RSA_PKCS1_1_5_SIGN);
            OperationResult rbr = ks.begin(appTok, "USRPKEY_rsa2048", KeymasterDefs.KM_PURPOSE_SIGN,
                    true, rsaSignParams, null, KeyStore.UID_SELF);
            check(rbr.resultCode == KeyStore.NO_ERROR, "begin RSA sign: " + rbr.resultCode);
            ks.update(rbr.token, null, plain);
            OperationResult rfr = ks.finish(rbr.token, null, null, null);
            check(rfr.resultCode == KeyStore.NO_ERROR && rfr.output != null && rfr.output.length == 256,
                    "RSA-2048 signature 256 bytes");
            PublicKey jcaRsaPub = KeyFactory.getInstance("RSA").generatePublic(new X509EncodedKeySpec(rsaPub.exportData));
            Signature rsaVer = Signature.getInstance("SHA256withRSA");
            rsaVer.initVerify(jcaRsaPub);
            rsaVer.update(plain);
            check(rsaVer.verify(rfr.output), "JCA verified RSA signature");

            KeymasterCertificateChain rsaChain = new KeymasterCertificateChain();
            check(ks.attestKey("USRPKEY_rsa2048", attParams, rsaChain) == KeyStore.NO_ERROR,
                    "RSA attestKey rc");
            check(rsaChain.getCertificates().size() == 3, "RSA attestKey 3-cert AOSP chain");
            X509Certificate rsaLeaf = (X509Certificate) cf.generateCertificate(
                    new ByteArrayInputStream(rsaChain.getCertificates().get(0)));
            X509Certificate rsaInter = (X509Certificate) cf.generateCertificate(
                    new ByteArrayInputStream(rsaChain.getCertificates().get(1)));
            X509Certificate rsaRoot = (X509Certificate) cf.generateCertificate(
                    new ByteArrayInputStream(rsaChain.getCertificates().get(2)));
            rsaLeaf.verify(rsaInter.getPublicKey());
            rsaInter.verify(rsaRoot.getPublicKey());
            rsaRoot.verify(rsaRoot.getPublicKey());
            System.clearProperty("saildroid.keystore.software_attestation");

            // Check list("USRPKEY_") contains all 4 keys stripped of prefix
            HashSet<String> keys = new HashSet<String>(Arrays.asList(ks.list("USRPKEY_", KeyStore.UID_SELF)));
            check(keys.contains("aes_gcm") && keys.contains("hmac") && keys.contains("ec256") && keys.contains("rsa2048"),
                    "list USRPKEY_ contains generated keys: " + keys);
            System.out.println("KEYSTORE_PHASE1=PASS");
        } else if ("persist".equals(mode)) {
            // Fresh JVM restart: keys and values must still exist and work!
            check(ks.exist("USRCERT_alpha", KeyStore.UID_SELF) == KeyStore.NO_ERROR, "persisted cert exists");
            check(ks.exist("USRPKEY_ec256", KeyStore.UID_SELF) == KeyStore.NO_ERROR, "persisted ec256 exists");
            ExportResult ecPub = ks.exportKey("USRPKEY_ec256", KeymasterDefs.KM_KEY_FORMAT_X509, null, null, KeyStore.UID_SELF);
            check(ecPub.resultCode == KeyStore.NO_ERROR && ecPub.exportData != null, "persisted ec256 export ok");
            check(ks.del("USRCERT_alpha", KeyStore.UID_SELF) == KeyStore.NO_ERROR, "del cert");
            check(ks.exist("USRCERT_alpha", KeyStore.UID_SELF) == KeyStore.KEY_NOT_FOUND, "deleted cert gone");
            System.out.println("KEYSTORE_PHASE2=PASS");
        } else if ("attest-pkg".equals(mode)) {
            KeymasterArguments attParams = new KeymasterArguments();
            attParams.addBytes(KeymasterDefs.KM_TAG_ATTESTATION_CHALLENGE, "pkg-attest".getBytes("UTF-8"));
            KeymasterCertificateChain chain = new KeymasterCertificateChain();
            int attRc = ks.attestKey("USRPKEY_ec256", attParams, chain);
            check(attRc == KeyStore.NO_ERROR, "attestKey pkg rc=" + attRc);
            CertificateFactory cf = CertificateFactory.getInstance("X.509");
            X509Certificate leafCert = (X509Certificate) cf.generateCertificate(
                    new ByteArrayInputStream(chain.getCertificates().get(0)));
            byte[] attExt = leafCert.getExtensionValue("1.3.6.1.4.1.11129.2.1.17");
            check(attExt != null && attExt.length > 64, "Attestation extension present");
            byte[] expectedCert = "TEST-X509-SIGNING-CERTIFICATE-DER-PAYLOAD".getBytes("UTF-8");
            byte[] expectedDigest = java.security.MessageDigest.getInstance("SHA-256").digest(expectedCert);
            byte[] wrongPkgDigest = java.security.MessageDigest.getInstance("SHA-256")
                    .digest("com.example.attested".getBytes("UTF-8"));
            byte[] expectedVerTlv = new byte[]{0x02, 0x03, 0x01, 0x23, (byte) 0xec}; // INTEGER 74732
            check(containsSubarray(attExt, expectedVerTlv),
                    "AttestationApplicationId must embed real PackageInfo.versionCode (74732)");
            check(containsSubarray(attExt, expectedDigest),
                    "AttestationApplicationId must embed SHA-256(Signature.toByteArray())");
            check(!containsSubarray(attExt, wrongPkgDigest),
                    "AttestationApplicationId must NOT hash packageName string as signature digest");
            System.out.println("KEYSTORE_PHASE3_PKG_ATTEST=PASS");
        }
    }

    private static boolean containsSubarray(byte[] haystack, byte[] needle) {
        if (haystack == null || needle == null || haystack.length < needle.length) return false;
        for (int i = 0; i <= haystack.length - needle.length; i++) {
            boolean match = true;
            for (int j = 0; j < needle.length; j++) {
                if (haystack[i + j] != needle[j]) { match = false; break; }
            }
            if (match) return true;
        }
        return false;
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
    p.add_argument('--classes', type=Path)
    p.add_argument('--keystore-so', type=Path)
    args = p.parse_args()

    java_bin = resolve_java_bin()
    jni_include = java_bin.parent / 'include'

    with tempfile.TemporaryDirectory(prefix='sd-keystore-test-') as tmp:
        work = Path(tmp)
        so_path = args.keystore_so
        if so_path is None or not so_path.is_file():
            so_path = work / 'libsdkeystore.so'
            cflags = subprocess.check_output(['pkg-config', '--cflags', 'libcrypto'], text=True).split()
            libs = subprocess.check_output(['pkg-config', '--libs', 'libcrypto'], text=True).split()
            subprocess.run([
                'g++', '-std=c++17', '-O2', '-shared', '-fPIC', '-Wl,-z,defs',
                f'-I{jni_include}', f'-I{jni_include / "linux"}',
                *cflags,
                str(REPO / 'native/keystore/prod/sdkeystore-jni.cpp'),
                '-o', str(so_path),
                *libs, '-pthread', '-ldl',
            ], check=True)

        shim_src = work / 'shims'
        shim_cls = work / 'shim-classes'
        test_cls = work / 'test-classes'
        for d in (shim_src / 'android/os', shim_cls, test_cls):
            d.mkdir(parents=True, exist_ok=True)
        (shim_src / 'android/os/Binder.java').write_text(BINDER_SHIM, encoding='utf-8')
        (shim_src / 'android/os/Process.java').write_text(PROCESS_SHIM, encoding='utf-8')
        (shim_src / 'android/os/Parcel.java').write_text(PARCEL_SHIM, encoding='utf-8')
        subprocess.run([
            str(java_bin / 'javac'), '--release', '8', '-cp', str(args.framework),
            '-d', str(shim_cls),
            str(shim_src / 'android/os/Binder.java'),
            str(shim_src / 'android/os/Process.java'),
            str(shim_src / 'android/os/Parcel.java'),
        ], check=True)

        ks_cls = args.classes
        if ks_cls is None or not (ks_cls / 'SdKeystoreService.class').is_file():
            ks_cls = work / 'ks-classes'
            ks_cls.mkdir()
            apk_shim = work / 'SdApkPackage.java'
            apk_shim.write_text('public final class SdApkPackage { public static final String DATA = "/tmp"; }\n', encoding='utf-8')
            subprocess.run([
                str(java_bin / 'javac'), '--release', '8', '-encoding', 'UTF-8', '-nowarn',
                '-cp', str(args.framework),
                '-d', str(ks_cls),
                str(apk_shim),
                str(REPO / 'scripts/device/SdKeystoreService.java'),
            ], check=True)

        driver_src = work / 'KeystoreContractDriver.java'
        driver_src.write_text(TEST_HARNESS, encoding='utf-8')
        cp = os.pathsep.join([str(shim_cls), str(ks_cls), str(args.framework)])
        subprocess.run([
            str(java_bin / 'javac'), '--release', '8', '-cp', cp,
            '-d', str(test_cls), str(driver_src),
        ], check=True)

        ks_dir = work / 'ks-store'
        run_cp = os.pathsep.join([str(test_cls), str(shim_cls), str(ks_cls), str(args.framework)])
        for mode in ('full', 'persist'):
            subprocess.run([
                str(java_bin / 'java'),
                f'-Dsaidroid.keystore.library={so_path}',
                f'-Dsaidroid.keystore.dir={ks_dir}',
                '-cp', run_cp,
                'KeystoreContractDriver', mode,
            ], check=True)

        pkg_shim_src = work / 'pkg-shim'
        pkg_shim_cls = work / 'pkg-shim-classes'
        pkg_shim_src.mkdir()
        pkg_shim_cls.mkdir()
        (pkg_shim_src / 'SdApkPackage.java').write_text(
            'import android.content.pm.PackageInfo;\n'
            'import android.content.pm.PackageManager;\n'
            'import android.content.pm.Signature;\n'
            'public final class SdApkPackage {\n'
            '    public static final String DATA = "/tmp";\n'
            '    public static PackageInfo packageInfo(int flags) {\n'
            '        PackageInfo pi = new PackageInfo();\n'
            '        pi.packageName = "com.example.attested";\n'
            '        pi.versionCode = 74732;\n'
            '        if ((flags & PackageManager.GET_SIGNATURES) != 0) {\n'
            '            try {\n'
            '                pi.signatures = new Signature[]{\n'
            '                    new Signature("TEST-X509-SIGNING-CERTIFICATE-DER-PAYLOAD".getBytes("UTF-8"))\n'
            '                };\n'
            '            } catch (Exception e) { throw new RuntimeException(e); }\n'
            '        }\n'
            '        return pi;\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )
        subprocess.run([
            str(java_bin / 'javac'), '--release', '8', '-cp', str(args.framework),
            '-d', str(pkg_shim_cls),
            str(pkg_shim_src / 'SdApkPackage.java'),
        ], check=True)
        attest_cp = os.pathsep.join([str(test_cls), str(pkg_shim_cls), str(shim_cls), str(ks_cls), str(args.framework)])
        subprocess.run([
            str(java_bin / 'java'),
            f'-Dsaidroid.keystore.library={so_path}',
            f'-Dsaidroid.keystore.dir={ks_dir}',
            '-Dsaidroid.package=com.example.attested',
            '-Dsaildroid.keystore.software_attestation=true',
            '-cp', attest_cp,
            'KeystoreContractDriver', 'attest-pkg',
        ], check=True)

    print('KEYSTORE_CONTRACTS=PASS|aes_gcm=ok|hmac_sha256=ok|ec256=ok|attest_v3=ok|attest_pkg_sig=ok|rsa2048=ok|persist=ok')


if __name__ == '__main__':
    main()
