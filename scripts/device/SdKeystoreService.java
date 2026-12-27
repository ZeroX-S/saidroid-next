import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.os.RemoteException;
import android.security.IKeystoreService;
import android.security.KeyStore;
import android.security.KeystoreArguments;
import android.security.keymaster.ExportResult;
import android.security.keymaster.KeyCharacteristics;
import android.security.keymaster.KeymasterArguments;
import android.security.keymaster.KeymasterBlob;
import android.security.keymaster.KeymasterCertificateChain;
import android.security.keymaster.KeymasterDefs;
import android.security.keymaster.OperationResult;
import java.io.File;
import java.lang.reflect.Field;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;

/**
 * API 28 software-backed Android KeyStore service (android.security.IKeystoreService)
 * backed by host OpenSSL 3 (libsdkeystore.so) and per-app private blob storage.
 */
public final class SdKeystoreService extends IKeystoreService.Stub {
    private static final SdKeystoreService INSTANCE = new SdKeystoreService();
    private static volatile boolean nativeLoaded;
    private static volatile boolean nativeReady;
    private static final Object INIT_LOCK = new Object();
    private static final ConcurrentHashMap<IBinder, Long> TOKEN_HANDLES = new ConcurrentHashMap<IBinder, Long>();

    private static native int nativeInit(String dir);
    private static native int nativeAddRngEntropy(byte[] entropy);
    private static native int nativeInsert(String alias, byte[] value);
    private static native byte[] nativeGet(String alias);
    private static native int nativeDel(String alias);
    private static native int nativeExist(String alias);
    private static native long nativeGetMtime(String alias);
    private static native String[] nativeList(String prefix);
    private static native int nativeClearUid();
    private static native int nativeIsEmpty();
    private static native byte[] nativeGenerateKey(
            String alias, int[] tags, long[] nums, byte[][] blobs, byte[] entropy, int[] rcOut);
    private static native byte[] nativeImportKey(
            String alias, int[] tags, long[] nums, byte[][] blobs, int format, byte[] data, int[] rcOut);
    private static native byte[] nativeGetKeyCharacteristics(String alias, int[] rcOut);
    private static native byte[] nativeExportKey(String alias, int format, int[] rcOut);
    private static native byte[] nativeBegin(
            String alias, int purpose, boolean pruneable, int[] tags, long[] nums, byte[][] blobs, byte[] entropy);
    private static native byte[] nativeUpdate(
            long handle, int[] tags, long[] nums, byte[][] blobs, byte[] input);
    private static native byte[] nativeFinish(
            long handle, int[] tags, long[] nums, byte[][] blobs, byte[] input, byte[] signature);
    private static native int nativeAbort(long handle);
    private static native byte[][] nativeAttestKey(
            String alias, int[] tags, long[] nums, byte[][] blobs, int[] rcOut);

    private SdKeystoreService() {}

    public static IBinder binder() {
        return INSTANCE;
    }

    public static void installProvider() {
        try {
            if (java.security.Security.getProvider("AndroidKeyStore") == null) {
                android.security.keystore.AndroidKeyStoreProvider.install();
                System.err.println("SDKEYSTORE=provider_installed|name=AndroidKeyStore");
            }
        } catch (Throwable failure) {
            System.err.println("SDKEYSTORE=provider_error|error=" + failure);
        }
    }

    public static boolean ensureInitialized() {
        if (nativeReady) return true;
        synchronized (INIT_LOCK) {
            if (nativeReady) return true;
            if (!nativeLoaded) {
                String lib = System.getProperty("saidroid.keystore.library");
                if (lib == null || lib.isEmpty()) {
                    String root = System.getenv("ANDROID_ROOT");
                    lib = (root != null && !root.isEmpty()) ? (root + "/lib/libsdkeystore.so") : "libsdkeystore.so";
                }
                try {
                    if (lib.startsWith("/")) System.load(lib);
                    else System.loadLibrary("sdkeystore");
                    nativeLoaded = true;
                } catch (Throwable failure) {
                    System.err.println("SDKEYSTORE=load_failed|error=" + failure);
                    return false;
                }
            }
            String customDir = System.getProperty("saidroid.keystore.dir");
            String dir;
            if (customDir != null && !customDir.isEmpty()) {
                dir = customDir;
            } else {
                String base = SdApkPackage.DATA;
                if (base == null || base.isEmpty()) {
                    base = System.getProperty("java.io.tmpdir", "/tmp");
                }
                dir = new File(base, "keystore").getAbsolutePath();
            }
            int rc = nativeInit(dir);
            nativeReady = (rc == KeyStore.NO_ERROR);
            return nativeReady;
        }
    }

    private static boolean uidAllowed(int uid) {
        return uid == KeyStore.UID_SELF || uid == Process.myUid();
    }

    private static final class FlatTags {
        int[] tags;
        long[] nums;
        byte[][] blobs;
    }

    @SuppressWarnings("unchecked")
    private static FlatTags flatten(KeymasterArguments args) {
        FlatTags ft = new FlatTags();
        if (args == null || args.size() == 0) {
            ft.tags = new int[0];
            ft.nums = new long[0];
            ft.blobs = new byte[0][];
            return ft;
        }
        try {
            Field f = KeymasterArguments.class.getDeclaredField("mArguments");
            f.setAccessible(true);
            List<Object> list = (List<Object>) f.get(args);
            int n = list == null ? 0 : list.size();
            ft.tags = new int[n];
            ft.nums = new long[n];
            ft.blobs = new byte[n][];
            for (int i = 0; i < n; i++) {
                Object item = list.get(i);
                Field tagField = item.getClass().getSuperclass().getDeclaredField("tag");
                tagField.setAccessible(true);
                int tag = tagField.getInt(item);
                ft.tags[i] = tag;
                int type = KeymasterDefs.getTagType(tag);
                if (type == KeymasterDefs.KM_ENUM || type == KeymasterDefs.KM_ENUM_REP) {
                    Field vf = item.getClass().getDeclaredField("value");
                    vf.setAccessible(true);
                    ft.nums[i] = vf.getInt(item);
                } else if (type == KeymasterDefs.KM_UINT || type == KeymasterDefs.KM_UINT_REP) {
                    Field vf = item.getClass().getDeclaredField("value");
                    vf.setAccessible(true);
                    ft.nums[i] = vf.getInt(item) & 0xffffffffL;
                } else if (type == KeymasterDefs.KM_ULONG || type == KeymasterDefs.KM_ULONG_REP) {
                    Field vf = item.getClass().getDeclaredField("value");
                    vf.setAccessible(true);
                    Object raw = vf.get(item);
                    if (raw instanceof BigInteger) ft.nums[i] = ((BigInteger) raw).longValue();
                    else if (raw instanceof Number) ft.nums[i] = ((Number) raw).longValue();
                } else if (type == KeymasterDefs.KM_DATE) {
                    Field vf = item.getClass().getDeclaredField("date");
                    vf.setAccessible(true);
                    Date d = (Date) vf.get(item);
                    ft.nums[i] = d != null ? d.getTime() : 0L;
                } else if (type == KeymasterDefs.KM_BOOL) {
                    ft.nums[i] = 1L;
                } else if (type == KeymasterDefs.KM_BYTES || type == KeymasterDefs.KM_BIGNUM) {
                    Field vf = item.getClass().getDeclaredField("blob");
                    vf.setAccessible(true);
                    ft.blobs[i] = (byte[]) vf.get(item);
                }
            }
            return ft;
        } catch (Throwable failure) {
            throw new IllegalStateException("Cannot flatten KeymasterArguments", failure);
        }
    }

    private static KeymasterArguments unpackTags(ByteBuffer bb) {
        KeymasterArguments out = new KeymasterArguments();
        if (bb == null || bb.remaining() < 4) return out;
        int count = bb.getInt();
        for (int i = 0; i < count; i++) {
            int tag = bb.getInt();
            long num = bb.getLong();
            int blen = bb.getInt();
            byte[] bytes = blen > 0 ? new byte[blen] : null;
            if (blen > 0) bb.get(bytes);
            int type = KeymasterDefs.getTagType(tag);
            if (type == KeymasterDefs.KM_ENUM || type == KeymasterDefs.KM_ENUM_REP) {
                out.addEnum(tag, (int) num);
            } else if (type == KeymasterDefs.KM_UINT || type == KeymasterDefs.KM_UINT_REP) {
                out.addUnsignedInt(tag, num & 0xffffffffL);
            } else if (type == KeymasterDefs.KM_ULONG || type == KeymasterDefs.KM_ULONG_REP) {
                out.addUnsignedLong(tag, KeymasterArguments.toUint64(num));
            } else if (type == KeymasterDefs.KM_DATE) {
                out.addDate(tag, new Date(num));
            } else if (type == KeymasterDefs.KM_BOOL) {
                out.addBoolean(tag);
            } else if (type == KeymasterDefs.KM_BYTES) {
                out.addBytes(tag, bytes != null ? bytes : new byte[0]);
            }
        }
        return out;
    }

    private static void populateCharacteristics(KeyCharacteristics outChars, byte[] packed) {
        if (outChars == null) return;
        outChars.hwEnforced = new KeymasterArguments();
        if (packed == null || packed.length < 4) {
            outChars.swEnforced = new KeymasterArguments();
            return;
        }
        ByteBuffer bb = ByteBuffer.wrap(packed).order(ByteOrder.LITTLE_ENDIAN);
        outChars.swEnforced = unpackTags(bb);
    }

    private static ExportResult makeExportResult(int resultCode, byte[] data) {
        Parcel p = Parcel.obtain();
        try {
            p.writeInt(resultCode);
            p.writeByteArray(data);
            p.setDataPosition(0);
            return ExportResult.CREATOR.createFromParcel(p);
        } finally {
            p.recycle();
        }
    }

    private static OperationResult unpackOpResult(byte[] packed, IBinder opToken, boolean isBegin) {
        if (packed == null || packed.length < 24) {
            return new OperationResult(KeyStore.SYSTEM_ERROR, null, 0L, 0, null, new KeymasterArguments());
        }
        ByteBuffer bb = ByteBuffer.wrap(packed).order(ByteOrder.LITTLE_ENDIAN);
        int rc = bb.getInt();
        long handle = bb.getLong();
        int consumed = bb.getInt();
        int outLen = bb.getInt();
        byte[] output = null;
        if (outLen > 0) {
            output = new byte[outLen];
            bb.get(output);
        } else if (rc == KeyStore.NO_ERROR && !isBegin) {
            output = new byte[0];
        }
        KeymasterArguments outParams = unpackTags(bb);
        IBinder token = null;
        if (isBegin && rc == KeyStore.NO_ERROR && handle != 0L) {
            token = (opToken != null) ? opToken : new Binder();
            TOKEN_HANDLES.put(token, handle);
        }
        return new OperationResult(rc, token, handle, consumed, output, outParams);
    }

    @Override public int getState(int userId) {
        return ensureInitialized() ? KeyStore.NO_ERROR : KeyStore.UNINITIALIZED;
    }

    @Override public byte[] get(String name, int uid) {
        if (!uidAllowed(uid) || !ensureInitialized() || name == null) return null;
        return nativeGet(name);
    }

    @Override public int insert(String name, byte[] item, int uid, int flags) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || name == null) return KeyStore.SYSTEM_ERROR;
        return nativeInsert(name, item != null ? item : new byte[0]);
    }

    @Override public int del(String name, int uid) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || name == null) return KeyStore.SYSTEM_ERROR;
        return nativeDel(name);
    }

    @Override public int exist(String name, int uid) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || name == null) return KeyStore.KEY_NOT_FOUND;
        return nativeExist(name);
    }

    @Override public String[] list(String prefix, int uid) {
        if (!uidAllowed(uid) || !ensureInitialized()) return new String[0];
        String[] res = nativeList(prefix != null ? prefix : "");
        return res != null ? res : new String[0];
    }

    @Override public int reset() {
        return ensureInitialized() ? nativeClearUid() : KeyStore.NO_ERROR;
    }

    @Override public int onUserPasswordChanged(int userId, String newPassword) { return KeyStore.NO_ERROR; }
    @Override public int lock(int userId) { return KeyStore.NO_ERROR; }
    @Override public int unlock(int userId, String userPassword) { return KeyStore.NO_ERROR; }

    @Override public int isEmpty(int userId) {
        return ensureInitialized() ? nativeIsEmpty() : 1;
    }

    @Override public int generate(String name, int uid, int keyType, int keySize, int flags, KeystoreArguments args) {
        return KeymasterDefs.KM_ERROR_UNIMPLEMENTED;
    }
    @Override public int import_key(String name, byte[] data, int uid, int flags) {
        return KeymasterDefs.KM_ERROR_UNIMPLEMENTED;
    }
    @Override public byte[] sign(String name, byte[] data) { return null; }
    @Override public int verify(String name, byte[] data, byte[] signature) { return KeymasterDefs.KM_ERROR_UNIMPLEMENTED; }
    @Override public byte[] get_pubkey(String name) { return null; }
    @Override public String grant(String name, int granteeUid) { return null; }
    @Override public int ungrant(String name, int granteeUid) { return KeyStore.NO_ERROR; }

    @Override public long getmtime(String name, int uid) {
        if (!uidAllowed(uid) || !ensureInitialized() || name == null) return -1L;
        return nativeGetMtime(name);
    }

    @Override public int is_hardware_backed(String string) { return 0; }

    @Override public int clear_uid(long uid) {
        if (!uidAllowed((int) uid)) return KeyStore.PERMISSION_DENIED;
        return ensureInitialized() ? nativeClearUid() : KeyStore.NO_ERROR;
    }

    @Override public int addRngEntropy(byte[] data, int flags) {
        if (!ensureInitialized()) return KeyStore.SYSTEM_ERROR;
        return nativeAddRngEntropy(data);
    }

    @Override public int generateKey(String alias, KeymasterArguments arguments, byte[] entropy,
                                     int uid, int flags, KeyCharacteristics outCharacteristics) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || alias == null) return KeyStore.SYSTEM_ERROR;
        if ((flags & KeyStore.FLAG_STRONGBOX) != 0) return KeyStore.HARDWARE_TYPE_UNAVAILABLE;
        FlatTags ft = flatten(arguments);
        int[] rcOut = new int[]{KeyStore.SYSTEM_ERROR};
        byte[] chars = nativeGenerateKey(alias, ft.tags, ft.nums, ft.blobs, entropy, rcOut);
        if (rcOut[0] == KeyStore.NO_ERROR) {
            populateCharacteristics(outCharacteristics, chars);
        }
        return rcOut[0];
    }

    @Override public int getKeyCharacteristics(String alias, KeymasterBlob clientId, KeymasterBlob appData,
                                               int uid, KeyCharacteristics outCharacteristics) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || alias == null) return KeyStore.SYSTEM_ERROR;
        int[] rcOut = new int[]{KeyStore.SYSTEM_ERROR};
        byte[] chars = nativeGetKeyCharacteristics(alias, rcOut);
        if (rcOut[0] == KeyStore.NO_ERROR) {
            populateCharacteristics(outCharacteristics, chars);
        }
        return rcOut[0];
    }

    @Override public int importKey(String alias, KeymasterArguments arguments, int format, byte[] keyData,
                                   int uid, int flags, KeyCharacteristics outCharacteristics) {
        if (!uidAllowed(uid)) return KeyStore.PERMISSION_DENIED;
        if (!ensureInitialized() || alias == null) return KeyStore.SYSTEM_ERROR;
        if ((flags & KeyStore.FLAG_STRONGBOX) != 0) return KeyStore.HARDWARE_TYPE_UNAVAILABLE;
        FlatTags ft = flatten(arguments);
        int[] rcOut = new int[]{KeyStore.SYSTEM_ERROR};
        byte[] chars = nativeImportKey(alias, ft.tags, ft.nums, ft.blobs, format, keyData, rcOut);
        if (rcOut[0] == KeyStore.NO_ERROR) {
            populateCharacteristics(outCharacteristics, chars);
        }
        return rcOut[0];
    }

    @Override public ExportResult exportKey(String alias, int format, KeymasterBlob clientId,
                                            KeymasterBlob appData, int uid) {
        if (!uidAllowed(uid)) return makeExportResult(KeyStore.PERMISSION_DENIED, null);
        if (!ensureInitialized() || alias == null) return makeExportResult(KeyStore.SYSTEM_ERROR, null);
        int[] rcOut = new int[]{KeyStore.SYSTEM_ERROR};
        byte[] data = nativeExportKey(alias, format, rcOut);
        return makeExportResult(rcOut[0], data);
    }

    @Override public OperationResult begin(IBinder appToken, String alias, int purpose, boolean pruneable,
                                           KeymasterArguments args, byte[] entropy, int uid) {
        if (!uidAllowed(uid)) {
            return new OperationResult(KeyStore.PERMISSION_DENIED, null, 0L, 0, null, new KeymasterArguments());
        }
        if (!ensureInitialized() || alias == null) {
            return new OperationResult(KeyStore.SYSTEM_ERROR, null, 0L, 0, null, new KeymasterArguments());
        }
        FlatTags ft = flatten(args);
        byte[] packed = nativeBegin(alias, purpose, pruneable, ft.tags, ft.nums, ft.blobs, entropy);
        final IBinder opToken = new Binder();
        OperationResult res = unpackOpResult(packed, opToken, true);
        if (res.resultCode == KeyStore.NO_ERROR && appToken != null && res.token != null) {
            final IBinder tok = res.token;
            try {
                appToken.linkToDeath(new IBinder.DeathRecipient() {
                    @Override public void binderDied() {
                        Long h = TOKEN_HANDLES.remove(tok);
                        if (h != null) nativeAbort(h);
                    }
                }, 0);
            } catch (RemoteException ignored) {
            }
        }
        return res;
    }

    @Override public OperationResult update(IBinder token, KeymasterArguments arguments, byte[] input) {
        if (!ensureInitialized() || token == null) {
            return new OperationResult(KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE, null, 0L, 0, null, new KeymasterArguments());
        }
        Long handle = TOKEN_HANDLES.get(token);
        if (handle == null) {
            return new OperationResult(KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE, null, 0L, 0, null, new KeymasterArguments());
        }
        FlatTags ft = flatten(arguments);
        byte[] packed = nativeUpdate(handle, ft.tags, ft.nums, ft.blobs, input);
        return unpackOpResult(packed, token, false);
    }

    @Override public OperationResult finish(IBinder token, KeymasterArguments arguments,
                                            byte[] signature, byte[] entropy) {
        if (!ensureInitialized() || token == null) {
            return new OperationResult(KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE, null, 0L, 0, null, new KeymasterArguments());
        }
        Long handle = TOKEN_HANDLES.remove(token);
        if (handle == null) {
            return new OperationResult(KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE, null, 0L, 0, null, new KeymasterArguments());
        }
        if (entropy != null && entropy.length > 0) nativeAddRngEntropy(entropy);
        FlatTags ft = flatten(arguments);
        byte[] packed = nativeFinish(handle, ft.tags, ft.nums, ft.blobs, null, signature);
        return unpackOpResult(packed, token, false);
    }

    @Override public int abort(IBinder token) {
        if (!ensureInitialized() || token == null) return KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE;
        Long handle = TOKEN_HANDLES.remove(token);
        if (handle == null) return KeymasterDefs.KM_ERROR_INVALID_OPERATION_HANDLE;
        return nativeAbort(handle);
    }

    @Override public boolean isOperationAuthorized(IBinder token) {
        return token != null && TOKEN_HANDLES.containsKey(token);
    }

    @Override public int addAuthToken(byte[] authToken) { return KeyStore.NO_ERROR; }
    @Override public int onUserAdded(int userId, int parentId) { return KeyStore.NO_ERROR; }
    @Override public int onUserRemoved(int userId) { return KeyStore.NO_ERROR; }
    private static byte[] derTlv(int tag, byte[] body) {
        int len = body != null ? body.length : 0;
        java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream(len + 6);
        bos.write(tag);
        if (len < 128) {
            bos.write(len);
        } else if (len < 256) {
            bos.write(0x81);
            bos.write(len);
        } else {
            bos.write(0x82);
            bos.write((len >> 8) & 0xff);
            bos.write(len & 0xff);
        }
        if (len > 0) bos.write(body, 0, len);
        return bos.toByteArray();
    }

    private static volatile String cachedAttestPkg;
    private static volatile byte[] cachedAttestAppId;

    private static int compareDerUnsigned(byte[] a, byte[] b) {
        int min = Math.min(a.length, b.length);
        for (int i = 0; i < min; i++) {
            int va = a[i] & 0xff;
            int vb = b[i] & 0xff;
            if (va != vb) return va - vb;
        }
        return a.length - b.length;
    }

    private static byte[] extractSignatureBytes(android.content.pm.Signature sig) {
        if (sig == null) return null;
        try {
            return sig.toByteArray();
        } catch (LinkageError hostJvmFallback) {
            // Android's compiled Signature.toByteArray() invokes ART's specialized
            // System.arraycopy(byte[],int,byte[],int,int) overload, which throws
            // NoSuchMethodError when contract tests run on standard OpenJDK.
            try {
                Field f = android.content.pm.Signature.class.getDeclaredField("mSignature");
                f.setAccessible(true);
                byte[] raw = (byte[]) f.get(sig);
                return raw != null ? raw.clone() : null;
            } catch (Throwable ignored) {
                return null;
            }
        }
    }

    private static byte[] buildDefaultAttestationAppId() {
        try {
            String pkg = System.getProperty("saidroid.package", "");
            long versionCode = 0L;
            boolean haveRealApkMeta = false;
            List<byte[]> certBlobs = new ArrayList<byte[]>(2);

            try {
                Class<?> apkCls = Class.forName("SdApkPackage");
                java.lang.reflect.Method pmMethod = apkCls.getMethod("packageInfo", int.class);
                Object rawInfo = pmMethod.invoke(
                        null, Integer.valueOf(android.content.pm.PackageManager.GET_SIGNATURES));
                if (rawInfo instanceof android.content.pm.PackageInfo) {
                    android.content.pm.PackageInfo pi = (android.content.pm.PackageInfo) rawInfo;
                    if (pi.packageName != null && !pi.packageName.isEmpty()) {
                        pkg = pi.packageName;
                    }
                    long piVer = pi.getLongVersionCode();
                    if (piVer != 0L) {
                        versionCode = piVer;
                    } else if (pi.versionCode != 0) {
                        versionCode = pi.versionCode;
                    }
                    if (pi.signatures != null && pi.signatures.length > 0) {
                        for (android.content.pm.Signature sig : pi.signatures) {
                            byte[] raw = extractSignatureBytes(sig);
                            if (raw != null && raw.length > 0) {
                                certBlobs.add(raw);
                            }
                        }
                        haveRealApkMeta = !certBlobs.isEmpty();
                    }
                }
            } catch (Throwable ignored) {
            }

            if (pkg == null || pkg.isEmpty()) pkg = "android";
            if (haveRealApkMeta && versionCode > 0L) {
                byte[] hit = cachedAttestAppId;
                if (hit != null && pkg.equals(cachedAttestPkg)) {
                    return hit;
                }
            }
            if (versionCode <= 0L) {
                versionCode = 1L;
                try {
                    String vc = System.getProperty("saidroid.version.code", "1");
                    if (vc != null && !vc.isEmpty()) versionCode = Math.max(1L, Long.parseLong(vc));
                } catch (Throwable ignored) {
                }
            }

            byte[] pkgBytes = pkg.getBytes(java.nio.charset.StandardCharsets.UTF_8);
            byte[] verInt = BigInteger.valueOf(versionCode).toByteArray();
            byte[] p1 = derTlv(0x04, pkgBytes);
            byte[] p2 = derTlv(0x02, verInt);
            byte[] pkgInfo = new byte[p1.length + p2.length];
            System.arraycopy(p1, 0, pkgInfo, 0, p1.length);
            System.arraycopy(p2, 0, pkgInfo, p1.length, p2.length);
            byte[] pkgSet = derTlv(0x31, derTlv(0x30, pkgInfo));

            java.security.MessageDigest sha = java.security.MessageDigest.getInstance("SHA-256");
            List<byte[]> derSigElements = new ArrayList<byte[]>(Math.max(1, certBlobs.size()));
            if (!certBlobs.isEmpty()) {
                for (byte[] cert : certBlobs) {
                    sha.reset();
                    byte[] elem = derTlv(0x04, sha.digest(cert));
                    boolean dup = false;
                    for (byte[] existing : derSigElements) {
                        if (java.util.Arrays.equals(existing, elem)) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) derSigElements.add(elem);
                }
                java.util.Collections.sort(derSigElements, new java.util.Comparator<byte[]>() {
                    @Override public int compare(byte[] a, byte[] b) {
                        return compareDerUnsigned(a, b);
                    }
                });
            } else {
                derSigElements.add(derTlv(0x04, sha.digest(pkgBytes)));
            }

            int sigSetBodyLen = 0;
            for (byte[] elem : derSigElements) sigSetBodyLen += elem.length;
            byte[] sigSetBody = new byte[sigSetBodyLen];
            int pos = 0;
            for (byte[] elem : derSigElements) {
                System.arraycopy(elem, 0, sigSetBody, pos, elem.length);
                pos += elem.length;
            }
            byte[] sigSet = derTlv(0x31, sigSetBody);

            byte[] seqBody = new byte[pkgSet.length + sigSet.length];
            System.arraycopy(pkgSet, 0, seqBody, 0, pkgSet.length);
            System.arraycopy(sigSet, 0, seqBody, pkgSet.length, sigSet.length);
            byte[] encoded = derTlv(0x30, seqBody);
            if (haveRealApkMeta) {
                cachedAttestPkg = pkg;
                cachedAttestAppId = encoded;
            }
            return encoded;
        } catch (Throwable ignored) {
            return new byte[0];
        }
    }

    private static final int KM_TAG_ATTESTATION_CHALLENGE = KeymasterDefs.KM_BYTES | 708;
    private static final int KM_TAG_ATTESTATION_APPLICATION_ID = KeymasterDefs.KM_BYTES | 709;
    private static final int KM_TAG_ATTESTATION_ID_BRAND = KeymasterDefs.KM_BYTES | 710;
    private static final int KM_TAG_ATTESTATION_ID_MODEL = KeymasterDefs.KM_BYTES | 717;
    private static final int KM_TAG_ATTESTATION_ID_SECOND_IMEI = KeymasterDefs.KM_BYTES | 723;

    private static boolean hasDeviceIdAttestationTag(int[] tags) {
        if (tags == null) return false;
        for (int tag : tags) {
            if ((tag >= KM_TAG_ATTESTATION_ID_BRAND && tag <= KM_TAG_ATTESTATION_ID_MODEL)
                    || tag == KM_TAG_ATTESTATION_ID_SECOND_IMEI) {
                return true;
            }
        }
        return false;
    }

    @Override public int attestKey(String alias, KeymasterArguments params, KeymasterCertificateChain outChain) {
        if (!ensureInitialized() || alias == null || outChain == null) return KeyStore.SYSTEM_ERROR;
        KeymasterArguments effective = params != null ? params : new KeymasterArguments();
        byte[] challenge = effective.getBytes(KM_TAG_ATTESTATION_CHALLENGE, null);
        if (challenge == null || challenge.length > 128) {
            return KeymasterDefs.KM_ERROR_INVALID_ARGUMENT;
        }
        FlatTags checkTags = flatten(effective);
        if (hasDeviceIdAttestationTag(checkTags.tags)) {
            return KeyStore.CANNOT_ATTEST_IDS;
        }
        // Without a hardware-provisioned TEE/StrongBox keybox (is_hardware_backed() == 0),
        // real non-emulator Android 9 devices return KM_ERROR_UNIMPLEMENTED (-100) rather than
        // emitting AOSP's emulator-only software attestation chain (whose intermediate EC cert
        // expired in Jan 2026). Software attestation remains opt-in for DER contract tests.
        if (!Boolean.getBoolean("saildroid.keystore.software_attestation")) {
            return KeymasterDefs.KM_ERROR_UNIMPLEMENTED;
        }
        if (effective.getBytes(KM_TAG_ATTESTATION_APPLICATION_ID, null) == null) {
            byte[] appId = buildDefaultAttestationAppId();
            if (appId.length > 0) {
                effective.addBytes(KM_TAG_ATTESTATION_APPLICATION_ID, appId);
            }
        }
        FlatTags ft = flatten(effective);
        int[] rcOut = new int[]{KeyStore.SYSTEM_ERROR};
        byte[][] certs = nativeAttestKey(alias, ft.tags, ft.nums, ft.blobs, rcOut);
        if (rcOut[0] == KeyStore.NO_ERROR && certs != null && certs.length > 0) {
            List<byte[]> list = new ArrayList<byte[]>(certs.length);
            for (byte[] c : certs) {
                if (c != null) list.add(c);
            }
            try {
                Field f = KeymasterCertificateChain.class.getDeclaredField("mCertificates");
                f.setAccessible(true);
                f.set(outChain, list);
            } catch (Throwable failure) {
                Parcel p = Parcel.obtain();
                try {
                    new KeymasterCertificateChain(list).writeToParcel(p, 0);
                    p.setDataPosition(0);
                    outChain.readFromParcel(p);
                } finally {
                    p.recycle();
                }
            }
        }
        return rcOut[0];
    }
    @Override public int attestDeviceIds(KeymasterArguments params, KeymasterCertificateChain outChain) {
        return KeyStore.CANNOT_ATTEST_IDS;
    }
    @Override public int onDeviceOffBody() { return KeyStore.NO_ERROR; }
    @Override public int importWrappedKey(String wrappedKeyAlias, byte[] wrappedKey, String wrappingKeyAlias,
                                          byte[] maskingKey, KeymasterArguments arguments,
                                          long rootSid, long fingerprintSid, KeyCharacteristics outCharacteristics) {
        return KeymasterDefs.KM_ERROR_UNIMPLEMENTED;
    }
    @Override public int presentConfirmationPrompt(IBinder listener, String promptText, byte[] extraData,
                                                   String locale, int uiOptionsAsFlags) {
        return KeyStore.CONFIRMATIONUI_UNIMPLEMENTED;
    }
    @Override public int cancelConfirmationPrompt(IBinder listener) {
        return KeyStore.CONFIRMATIONUI_UNIMPLEMENTED;
    }
    @Override public boolean isConfirmationPromptSupported() { return false; }
    @Override public int onKeyguardVisibilityChanged(boolean isShowing, int userId) { return KeyStore.NO_ERROR; }
}
