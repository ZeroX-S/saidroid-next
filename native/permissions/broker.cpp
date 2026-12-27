#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QRegExp>
#include <QSaveFile>
#include <QSet>
#include <QSocketNotifier>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "decision.h"

static QByteArray readAllBytes(const QString &path, size_t maxBytes = 1024 * 1024) {
    const QByteArray encoded = path.toLocal8Bit();
    const int fd = open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return QByteArray();
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return QByteArray();
    }
    QByteArray out;
    char buf[16384];
    while (static_cast<size_t>(out.size()) < maxBytes) {
        const size_t want = std::min(sizeof(buf), maxBytes - static_cast<size_t>(out.size()));
        const ssize_t n = read(fd, buf, want);
        if (n > 0) {
            out.append(buf, static_cast<int>(n));
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            out.clear();
            break;
        }
    }
    close(fd);
    return out;
}

static bool trustedDirectory(const QString &path) {
    struct stat status;
    return lstat(path.toLocal8Bit().constData(), &status) == 0 && S_ISDIR(status.st_mode)
        && status.st_uid == 0 && !(status.st_mode & 0022);
}

static int acquireStoreLock() {
    const QString directory = "/var/lib/saildroid-app-permissions";
    for (const QString &parent : {QString("/"), QString("/var"), QString("/var/lib")}) {
        if (!trustedDirectory(parent)) return -1;
    }
    if (!QFileInfo::exists(directory) && !QDir().mkdir(directory)) return -1;
    if (!trustedDirectory(directory)) return -1;
    const int lock = open((directory + "/.lock").toLocal8Bit().constData(),
                          O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    if (lock < 0) return -1;
    struct stat status;
    if (fstat(lock, &status) || !S_ISREG(status.st_mode) || status.st_uid || (status.st_mode & 0022)
        || flock(lock, LOCK_EX)) {
        close(lock);
        return -1;
    }
    return lock;
}

struct StatDigestEntry {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;
    time_t ctimeSec = 0;
    long ctimeNsec = 0;
    QString sha256;
};

static QMutex g_digestMutex;
static QMap<QString, StatDigestEntry> g_digestCache;
static std::atomic<bool> g_digestCacheDirty{false};

static bool statMatchesEntry(const struct stat &st, const StatDigestEntry &entry) {
    return entry.dev == st.st_dev && entry.ino == st.st_ino && entry.size == st.st_size
        && entry.mtimeSec == st.st_mtim.tv_sec && entry.mtimeNsec == st.st_mtim.tv_nsec
        && entry.ctimeSec == st.st_ctim.tv_sec && entry.ctimeNsec == st.st_ctim.tv_nsec
        && entry.sha256.size() == 64;
}

static void loadPersistedDigestCache() {
    const int lock = acquireStoreLock();
    if (lock < 0) return;
    const QString cachePath = "/var/lib/saildroid-app-permissions/.apk-digests.json";
    struct stat st;
    if (lstat(cachePath.toLocal8Bit().constData(), &st) == 0 && S_ISREG(st.st_mode)
        && st.st_uid == 0 && !(st.st_mode & 0077)) {
        const QJsonObject root = QJsonDocument::fromJson(readAllBytes(cachePath, 2 * 1024 * 1024)).object();
        QMutexLocker locker(&g_digestMutex);
        const QRegExp hex64("^[0-9a-f]{64}$");
        for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
            if (!it.value().isObject() || g_digestCache.size() >= 512) continue;
            const QJsonObject obj = it.value().toObject();
            const QString sha = obj.value("sha256").toString(QString()).toLower();
            if (!hex64.exactMatch(sha)) continue;
            StatDigestEntry entry;
            entry.dev = static_cast<dev_t>(obj.value("dev").toVariant().toULongLong());
            entry.ino = static_cast<ino_t>(obj.value("ino").toVariant().toULongLong());
            entry.size = static_cast<off_t>(obj.value("size").toVariant().toLongLong());
            entry.mtimeSec = static_cast<time_t>(obj.value("mtime_sec").toVariant().toLongLong());
            entry.mtimeNsec = static_cast<long>(obj.value("mtime_nsec").toVariant().toLongLong());
            entry.ctimeSec = static_cast<time_t>(obj.value("ctime_sec").toVariant().toLongLong());
            entry.ctimeNsec = static_cast<long>(obj.value("ctime_nsec").toVariant().toLongLong());
            entry.sha256 = sha;
            g_digestCache.insert(it.key(), entry);
        }
    }
    close(lock);
}

static void savePersistedDigestCacheIfDirty() {
    if (!g_digestCacheDirty.exchange(false)) return;
    const int lock = acquireStoreLock();
    if (lock < 0) return;
    QJsonObject root;
    {
        QMutexLocker locker(&g_digestMutex);
        for (auto it = g_digestCache.constBegin(); it != g_digestCache.constEnd(); ++it) {
            QJsonObject obj;
            obj.insert("dev", static_cast<qint64>(it->dev));
            obj.insert("ino", static_cast<qint64>(it->ino));
            obj.insert("size", static_cast<qint64>(it->size));
            obj.insert("mtime_sec", static_cast<qint64>(it->mtimeSec));
            obj.insert("mtime_nsec", static_cast<qint64>(it->mtimeNsec));
            obj.insert("ctime_sec", static_cast<qint64>(it->ctimeSec));
            obj.insert("ctime_nsec", static_cast<qint64>(it->ctimeNsec));
            obj.insert("sha256", it->sha256);
            root.insert(it.key(), obj);
        }
    }
    const QString cachePath = "/var/lib/saildroid-app-permissions/.apk-digests.json";
    QSaveFile file(cachePath);
    if (file.open(QIODevice::WriteOnly)) {
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        (void)file.commit();
    }
    close(lock);
}

static QString cachedDigest(const QString &path) {
    const QByteArray encoded = path.toLocal8Bit();
    const int fd = open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return QString();
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return QString();
    }
    {
        QMutexLocker locker(&g_digestMutex);
        auto it = g_digestCache.find(path);
        if (it != g_digestCache.end() && statMatchesEntry(st, *it)) {
            const QString hit = it->sha256;
            close(fd);
            return hit;
        }
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray chunk(1024 * 1024, Qt::Uninitialized);
    for (;;) {
        const ssize_t n = read(fd, chunk.data(), static_cast<size_t>(chunk.size()));
        if (n > 0) {
            hash.addData(chunk.constData(), static_cast<int>(n));
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            close(fd);
            return QString();
        }
    }
    close(fd);
    const QString result = QString::fromLatin1(hash.result().toHex());
    {
        QMutexLocker locker(&g_digestMutex);
        if (g_digestCache.size() >= 512) {
            g_digestCache.erase(g_digestCache.begin());
        }
        StatDigestEntry entry;
        entry.dev = st.st_dev;
        entry.ino = st.st_ino;
        entry.size = st.st_size;
        entry.mtimeSec = st.st_mtim.tv_sec;
        entry.mtimeNsec = st.st_mtim.tv_nsec;
        entry.ctimeSec = st.st_ctim.tv_sec;
        entry.ctimeNsec = st.st_ctim.tv_nsec;
        entry.sha256 = result;
        g_digestCache.insert(path, entry);
    }
    g_digestCacheDirty.store(true);
    return result;
}

static bool fastVerifyApkDigest(const QString &path, const QString &expectedSha) {
    if (expectedSha.size() != 64) return false;
    const QByteArray encoded = path.toLocal8Bit();
    const int fd = open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    {
        QMutexLocker locker(&g_digestMutex);
        auto it = g_digestCache.find(path);
        if (it != g_digestCache.end() && statMatchesEntry(st, *it)) {
            const bool ok = (it->sha256 == expectedSha);
            close(fd);
            return ok;
        }
    }
    close(fd);
    return cachedDigest(path) == expectedSha;
}

static const QMap<QString, QString> &supportedPermissions() {
    static const QMap<QString, QString> map = {
        {"android.permission.CAMERA", QString::fromUtf8("使用摄像头拍摄照片和视频")},
        {"android.permission.RECORD_AUDIO", QString::fromUtf8("使用麦克风录音")},
        {"android.permission.READ_EXTERNAL_STORAGE", QString::fromUtf8("读取共享照片和媒体文件")},
        {"android.permission.WRITE_EXTERNAL_STORAGE", QString::fromUtf8("写入与保存共享文件")},
        {"android.permission.USE_SIP", QString::fromUtf8("使用网络语音通话 (SIP)")},
        {"android.permission.ACCESS_FINE_LOCATION", QString::fromUtf8("获取精确位置信息 (GPS)")},
        {"android.permission.ACCESS_COARSE_LOCATION", QString::fromUtf8("获取大致位置信息 (网络)")}
    };
    return map;
}

static bool validPackageName(const QString &package) {
    static const QRegExp pattern("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+");
    return pattern.exactMatch(package)
        && package != "android" && !package.startsWith("org.saildroid.");
}

class DigestPrewarmThread : public QThread {
protected:
    void run() override {
        const QDir appsDir("/home/art/apps");
        if (!appsDir.exists()) return;
        for (const QString &pkg : appsDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (!validPackageName(pkg)) continue;
            const QString folder = appsDir.filePath(pkg);
            const QJsonObject app = QJsonDocument::fromJson(readAllBytes(folder + "/record.json")).object();
            const QFileInfo apk(app.value("apk").toString(QString()));
            const QString canon = apk.canonicalFilePath();
            if (apk.isFile() && !apk.isSymLink() && canon.startsWith(folder + "/versions/")) {
                (void)cachedDigest(canon);
            }
        }
        savePersistedDigestCacheIfDirty();
    }
};

static const QString &cachedBootId() {
    static const QString boot = QString::fromLatin1(readAllBytes("/proc/sys/kernel/random/boot_id")).trimmed();
    return boot;
}

static QString cachedCurrentRoot() {
    static time_t lastCtimeSec = 0;
    static long lastCtimeNsec = 0;
    static ino_t lastIno = 0;
    static QString cachedRoot;
    struct stat st;
    if (lstat("/home/art/current", &st) == 0) {
        if (!cachedRoot.isEmpty() && st.st_ino == lastIno
            && st.st_ctim.tv_sec == lastCtimeSec && st.st_ctim.tv_nsec == lastCtimeNsec) {
            return cachedRoot;
        }
        cachedRoot = QFileInfo("/home/art/current").canonicalFilePath();
        lastIno = st.st_ino;
        lastCtimeSec = st.st_ctim.tv_sec;
        lastCtimeNsec = st.st_ctim.tv_nsec;
        return cachedRoot;
    }
    return QFileInfo("/home/art/current").canonicalFilePath();
}

struct Identity {
    QString package, label, iconUrl, apk, sha, signers, root;
    uint pid = 0;
    uid_t uid = 0;
    qulonglong start = 0;
};

static bool processMatches(const Identity &owner) {
    const QString proc = "/proc/" + QString::number(owner.pid);
    struct stat status;
    if (stat(proc.toLocal8Bit().constData(), &status) || status.st_uid != owner.uid) return false;
    const QByteArray raw = readAllBytes(proc + "/stat");
    const int paren = raw.lastIndexOf(") ");
    if (paren < 0) return false;
    const QList<QByteArray> fields = raw.mid(paren + 2).simplified().split(' ');
    return fields.size() > 19 && fields[0] != "Z" && fields[0] != "X"
        && fields[19].toULongLong() == owner.start
        && QFileInfo(proc + "/exe").canonicalFilePath() == owner.root + "/libexec/saildroid-host";
}

static QString parseSignersCanonical(const QJsonValue &val) {
    if (!val.isArray()) return QString();
    const QJsonArray arr = val.toArray();
    if (arr.isEmpty() || arr.size() > 32) return QString();
    QStringList list;
    static const QRegExp hex64("^[0-9a-f]{64}$");
    for (const QJsonValue &entry : arr) {
        const QString s = entry.toString(QString()).trimmed().toLower();
        if (!hex64.exactMatch(s)) return QString();
        list.append(s);
    }
    list.sort();
    list.removeDuplicates();
    return list.join(',');
}

static bool resolveInstalledApp(const QString &package, Identity &owner) {
    if (!validPackageName(package)) return false;
    const QString folder = "/home/art/apps/" + package;
    const QJsonObject app = QJsonDocument::fromJson(readAllBytes(folder + "/record.json")).object();
    const QFileInfo apk(app["apk"].toString(QString()));
    owner.package = package;
    owner.apk = apk.canonicalFilePath();
    if (app["package"].toString(QString()) != package || !apk.isFile()
        || apk.isSymLink() || !owner.apk.startsWith(folder + "/versions/")) {
        return false;
    }
    const QString expectedSha = app["apkSha256"].toString(QString()).trimmed().toLower();
    if (!fastVerifyApkDigest(owner.apk, expectedSha)) return false;
    owner.sha = expectedSha;
    if (g_digestCacheDirty.load()) {
        QTimer::singleShot(150, [] { savePersistedDigestCacheIfDirty(); });
    }
    owner.signers = parseSignersCanonical(app["signers"]);
    if (owner.signers.isEmpty()) return false;
    const QString label = app["label"].toString(QString()).trimmed();
    owner.label = label.isEmpty() ? package : label;
    const QFileInfo iconInfo(app["icon"].toString(QString()));
    const QString iconCanon = iconInfo.canonicalFilePath();
    if (iconInfo.isFile() && !iconInfo.isSymLink() && iconCanon.startsWith(folder + "/versions/")) {
        owner.iconUrl = QUrl::fromLocalFile(iconCanon).toString();
    } else {
        owner.iconUrl.clear();
    }
    return true;
}

static bool verifyRunningSession(const QDBusMessage &message, const QDBusConnection &bus,
                                 const QString &expectedPackage, Identity &owner) {
    const auto pid = bus.interface()->servicePid(message.service());
    const auto uid = bus.interface()->serviceUid(message.service());
    if (!pid.isValid() || !uid.isValid() || uid.value() < 1000) return false;
    owner.pid = pid.value();
    owner.uid = uid.value();
    owner.root = cachedCurrentRoot();
    if (!owner.root.startsWith("/opt/saildroid/releases/")) return false;
    const QString &boot = cachedBootId();
    // Read exclusively from the manager-owned sessions registry directory,
    // which is mounted read-only to sandboxed apps under Landlock.
    const QDir states("/run/user/" + QString::number(owner.uid) + "/saildroid/sessions");
    for (const QString &entry : states.entryList({expectedPackage + "*.json"}, QDir::Files)) {
        const QJsonObject record = QJsonDocument::fromJson(readAllBytes(states.filePath(entry))).object();
        if (record["pid"].toInt() != int(owner.pid)
            || record["package"].toString(QString()) != expectedPackage
            || record["boot"].toString(QString()) != boot
            || record["component"].toString(QString()) != owner.root) {
            continue;
        }
        owner.start = qulonglong(record["start_ticks"].toDouble());
        if (processMatches(owner)) return true;
    }
    return false;
}

static bool identify(const QDBusMessage &message, const QDBusConnection &bus,
                     const QString &package, Identity &owner) {
    return verifyRunningSession(message, bus, package, owner) && resolveInstalledApp(package, owner);
}

static bool identifyManagerOrRoot(const QDBusMessage &message, const QDBusConnection &bus,
                                  const QString &targetPackage, Identity &targetOwner,
                                  bool requireInstalled) {
    if (!validPackageName(targetPackage)) return false;
    const auto uid = bus.interface()->serviceUid(message.service());
    if (uid.isValid() && uid.value() == 0) {
        targetOwner.uid = 0;
        targetOwner.root = cachedCurrentRoot();
        targetOwner.package = targetPackage;
        return requireInstalled ? resolveInstalledApp(targetPackage, targetOwner) : true;
    }
    Identity managerOwner;
    if (!verifyRunningSession(message, bus, "org.saildroid.manager", managerOwner)) return false;
    targetOwner.uid = managerOwner.uid;
    targetOwner.root = managerOwner.root;
    targetOwner.package = targetPackage;
    return requireInstalled ? resolveInstalledApp(targetPackage, targetOwner) : true;
}

static bool identifyCallerOrManager(const QDBusMessage &message, const QDBusConnection &bus,
                                    const QString &targetPackage, Identity &targetOwner) {
    if (identify(message, bus, targetPackage, targetOwner)) return true;
    return identifyManagerOrRoot(message, bus, targetPackage, targetOwner, true);
}

static bool readStoreUnlocked(const Identity &owner, QMap<QString, QString> &outValues) {
    outValues.clear();
    const QString path = "/var/lib/saildroid-app-permissions/" + owner.package + ".properties";
    struct stat status;
    if (!QFileInfo(path).exists() && !QFileInfo(path).isSymLink()) return true;
    if (lstat(path.toLocal8Bit().constData(), &status) || !S_ISREG(status.st_mode)
        || status.st_uid || (status.st_mode & 0022)) {
        return false;
    }
    QMap<QString, QString> loaded;
    for (const QByteArray &row : readAllBytes(path).split('\n')) {
        const int divider = row.indexOf('=');
        if (divider > 0) {
            loaded[QString::fromUtf8(row.left(divider)).trimmed()] =
                QString::fromUtf8(row.mid(divider + 1)).trimmed();
        }
    }
    const QString storedSigners = loaded.value("signers");
    const bool identityMatches = loaded.value("package") == owner.package
        && ((!storedSigners.isEmpty() && storedSigners == owner.signers)
            || (storedSigners.isEmpty() && loaded.value("apk.sha256") == owner.sha));
    if (identityMatches) {
        for (auto it = loaded.constBegin(); it != loaded.constEnd(); ++it) {
            if (supportedPermissions().contains(it.key())
                && (it.value() == "granted" || it.value() == "denied")) {
                outValues.insert(it.key(), it.value());
            }
        }
    }
    return true;
}

static bool saveDecisions(const Identity &owner, const QMap<QString, QString> &updates) {
    const int lock = acquireStoreLock();
    if (lock < 0) return false;
    QMap<QString, QString> values;
    if (!readStoreUnlocked(owner, values)) {
        close(lock);
        return false;
    }
    for (auto it = updates.constBegin(); it != updates.constEnd(); ++it) {
        if (!supportedPermissions().contains(it.key())) continue;
        if (it.value() == "default" || it.value().isEmpty()) {
            values.remove(it.key());
        } else if (it.value() == "granted" || it.value() == "denied") {
            values.insert(it.key(), it.value());
        }
    }
    values.insert("package", owner.package);
    values.insert("signers", owner.signers);
    values.insert("apk.sha256", owner.sha);

    const QString path = "/var/lib/saildroid-app-permissions/" + owner.package + ".properties";
    QSaveFile file(path);
    bool ok = file.open(QIODevice::WriteOnly);
    if (ok) {
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                            | QFileDevice::ReadGroup | QFileDevice::ReadOther);
        for (auto entry = values.constBegin(); entry != values.constEnd(); ++entry) {
            file.write((entry.key() + "=" + entry.value() + "\n").toUtf8());
        }
        ok = file.commit();
    }
    close(lock);
    return ok;
}

static bool clearDecisions(const QString &package) {
    if (!validPackageName(package)) return false;
    const int lock = acquireStoreLock();
    if (lock < 0) return false;
    const QString path = "/var/lib/saildroid-app-permissions/" + package + ".properties";
    const QByteArray encoded = path.toLocal8Bit();
    struct stat status;
    bool ok = true;
    if (lstat(encoded.constData(), &status) == 0) {
        if (!S_ISREG(status.st_mode) || status.st_uid != 0) {
            ok = false;
        } else {
            ok = (unlink(encoded.constData()) == 0 || errno == ENOENT);
        }
    } else if (errno != ENOENT) {
        ok = false;
    }
    close(lock);
    return ok;
}

class Prompt : public QProcess {
    void setupChildProcess() override {
        // Elevate interactive UI priority before dropping root privileges.
        (void)setpriority(PRIO_PROCESS, 0, -4);
        // Strictly async-signal-safe: all NSS/group lookups happened before fork().
        if (setgroups(groups.size(), groups.empty() ? nullptr : groups.data()) != 0
            || setgid(gid) != 0 || setuid(uid) != 0) {
            _exit(125);
        }
    }
public:
    uid_t uid = 0;
    gid_t gid = 0;
    std::vector<gid_t> groups;
};

static bool safeDriverPathValue(const QString &val) {
    if (val.isEmpty() || val.contains("..")) return false;
    const QStringList parts = val.split(':', QString::SkipEmptyParts);
    if (parts.isEmpty()) return false;
    for (const QString &p : parts) {
        if (!p.startsWith('/') || p.startsWith("/home/") || p.startsWith("/tmp/")
            || p.startsWith("/var/tmp/") || p.startsWith("/run/")) {
            return false;
        }
    }
    return true;
}

static void importUserSessionDisplayEnv(QProcessEnvironment &env, uid_t targetUid) {
    static const QSet<QString> exactAllowed = {
        "WAYLAND_DISPLAY", "LANG",
        "EGL_DRIVER", "EGL_PLATFORM", "GALLIUM_DRIVER", "HYBRIS_EGLPLATFORM", "LIBGLESV2",
        "MESA_LOADER_DRIVER_OVERRIDE", "MESA_VK_WSI_DEBUG", "TREBLE_TESTING_OVERRIDE",
        "QMLSCENE_DEVICE", "QML_FIXED_ANIMATION_STEP",
        "QSG_FIXED_ANIMATION_STEP", "QSG_RENDER_LOOP",
        "QT_OPENGL_NO_BGRA", "QT_QPA_PLATFORM", "QT_QPA_GENERIC_PLUGINS",
        "QT_WAYLAND_COMPOSITOR_NO_THROTTLE", "QT_WAYLAND_DISABLE_WINDOWDECORATION",
        "QT_WAYLAND_FORCE_DPI", "QT_WAYLAND_RESIZE_AFTER_SWAP",
        "QT_DF_BASE", "QT_DF_BASEDEVIATION", "QT_DF_RANGE",
        "QT_DF_SCALEFORMAXDEV", "QT_DF_SCALEFORNODEV"
    };
    static const QSet<QString> pathAllowed = {
        "LIBGL_DRIVERS_PATH", "VK_DRIVER_FILES", "VK_ICD_FILENAMES"
    };

    const QDir procDir("/proc");
    for (const QString &entry : procDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        (void)entry.toUInt(&ok);
        if (!ok) continue;
        const QString base = "/proc/" + entry;
        struct stat st;
        if (lstat(base.toLocal8Bit().constData(), &st) != 0 || st.st_uid != targetUid) continue;
        const QByteArray comm = readAllBytes(base + "/comm").trimmed();
        if (comm != "systemd") continue;
        const QByteArray rawEnv = readAllBytes(base + "/environ");
        if (rawEnv.isEmpty()) continue;
        for (const QByteArray &item : rawEnv.split('\0')) {
            const int eq = item.indexOf('=');
            if (eq <= 0) continue;
            const QString key = QString::fromLocal8Bit(item.left(eq));
            const QString val = QString::fromLocal8Bit(item.mid(eq + 1));
            if (val.isEmpty()) continue;
            if (exactAllowed.contains(key)) {
                env.insert(key, val);
            } else if (pathAllowed.contains(key) && safeDriverPathValue(val)) {
                env.insert(key, val);
            }
        }
        break;
    }
}

static bool configureUserProcess(Prompt *child, uid_t targetUid) {
    passwd *pw = getpwuid(targetUid);
    if (!pw) return false;
    child->uid = targetUid;
    child->gid = pw->pw_gid;
    int ngroups = 32;
    std::vector<gid_t> resolvedGroups(static_cast<size_t>(ngroups));
    if (getgrouplist(pw->pw_name, pw->pw_gid, resolvedGroups.data(), &ngroups) < 0 && ngroups > 0) {
        resolvedGroups.resize(static_cast<size_t>(ngroups));
        if (getgrouplist(pw->pw_name, pw->pw_gid, resolvedGroups.data(), &ngroups) < 0) {
            ngroups = 0;
        }
    }
    if (ngroups > 0) {
        resolvedGroups.resize(static_cast<size_t>(ngroups));
        child->groups = std::move(resolvedGroups);
    } else {
        child->groups = {pw->pw_gid};
    }
    QProcessEnvironment env;
    env.insert("PATH", "/usr/bin:/bin");
    env.insert("HOME", QString::fromLocal8Bit(pw->pw_dir));
    env.insert("XDG_RUNTIME_DIR", "/run/user/" + QString::number(targetUid));
    env.insert("DBUS_SESSION_BUS_ADDRESS",
               "unix:path=/run/user/" + QString::number(targetUid) + "/dbus/user_bus_socket");
    env.insert("WAYLAND_DISPLAY", "../../display/wayland-0");
    env.insert("QT_QPA_PLATFORM", "wayland");
    env.insert("EGL_PLATFORM", "wayland");
    importUserSessionDisplayEnv(env, targetUid);
    if (!env.contains("HYBRIS_EGLPLATFORM") && !env.contains("GALLIUM_DRIVER") && !env.contains("EGL_DRIVER")) {
        env.insert("HYBRIS_EGLPLATFORM", "wayland");
    }
    child->setProcessEnvironment(env);
    return true;
}

struct QueuedPrompt {
    QDBusMessage request;
    Identity owner;
    QStringList permissions;
    bool legacyBooleanReply = false;
    qint64 enqueuedMs = 0;
};

struct UiDaemon {
    uid_t uid = 0;
    Prompt *process = nullptr;
    bool ready = false;
    bool failed = false;
    QByteArray stdoutBuf;
    QByteArray pendingCommand;
};

class Broker : public QDBusVirtualObject {
    bool activePrompt = false;
    int nextRequestId = 0;
    int activeRequestId = 0;
    QueuedPrompt activeJob;
    QStringList activeLines;
    QTimer *activeTimeout = nullptr;
    QList<QueuedPrompt> queue;
    QMap<uid_t, UiDaemon *> daemons;
    QDBusConnection *busRef = nullptr;

    static bool userWaylandReady(uid_t uid) {
        if (uid < 1000) return false;
        const QByteArray runDir = ("/run/user/" + QString::number(uid)).toLocal8Bit();
        struct stat st;
        if (lstat(runDir.constData(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != uid) {
            return false;
        }
        if (lstat("/run/display/wayland-0", &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == uid) {
            return true;
        }
        const QByteArray userDispSock = runDir + "/display/wayland-0";
        if (lstat(userDispSock.constData(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            return true;
        }
        const QByteArray userSock = runDir + "/wayland-0";
        if (lstat(userSock.constData(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            return true;
        }
        return false;
    }

    UiDaemon *ensureUiDaemon(uid_t uid) {
        if (!userWaylandReady(uid)) return nullptr;
        UiDaemon *existing = daemons.value(uid, nullptr);
        if (existing) {
            if (existing->process && existing->process->state() != QProcess::NotRunning && !existing->failed) {
                return existing;
            }
            daemons.remove(uid);
            if (existing->process) existing->process->deleteLater();
            delete existing;
        }
        Prompt *proc = new Prompt;
        if (!configureUserProcess(proc, uid)) {
            delete proc;
            return nullptr;
        }
        proc->setProcessChannelMode(QProcess::SeparateChannels);
        UiDaemon *daemon = new UiDaemon;
        daemon->uid = uid;
        daemon->process = proc;
        daemons.insert(uid, daemon);

        QObject::connect(proc, &QProcess::readyReadStandardOutput, proc, [this, daemon] {
            if (!daemon->process) return;
            daemon->stdoutBuf.append(daemon->process->readAllStandardOutput());
            int nl = -1;
            while ((nl = daemon->stdoutBuf.indexOf('\n')) >= 0) {
                const QByteArray rawLine = daemon->stdoutBuf.left(nl).trimmed();
                daemon->stdoutBuf.remove(0, nl + 1);
                if (rawLine.isEmpty()) continue;
                const QJsonObject msg = QJsonDocument::fromJson(rawLine).object();
                if (msg.contains("ready")) {
                    if (msg.value("ready").toBool(false)) {
                        daemon->ready = true;
                        qInfo("SDPERMISSION_HOST=ui_daemon_ready|uid=%u", unsigned(daemon->uid));
                        if (!daemon->pendingCommand.isEmpty()) {
                            const QByteArray cmd = daemon->pendingCommand;
                            daemon->pendingCommand.clear();
                            daemon->process->write(cmd);
                        }
                    } else {
                        daemon->failed = true;
                        daemon->process->kill();
                    }
                    continue;
                }
                if (msg.contains("shown")) {
                    const int shownId = msg.value("shown").toInt();
                    if (activePrompt && shownId == activeRequestId) {
                        const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - activeJob.enqueuedMs;
                        qInfo("SDPERMISSION_HOST=shown|mode=ui-daemon|package=%s|label=%s|count=%d|latency_ms=%lld",
                              qPrintable(activeJob.owner.package), qPrintable(activeJob.owner.label),
                              activeJob.permissions.size(), static_cast<long long>(elapsed));
                    }
                    continue;
                }
                if (msg.contains("id") && msg.contains("code")) {
                    const int id = msg.value("id").toInt();
                    const int code = msg.value("code").toInt(-1);
                    if (activePrompt && id == activeRequestId) {
                        completeActivePrompt(code, true);
                    }
                }
            }
        });

        QObject::connect(
            proc,
            static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            proc,
            [this, uid, daemon](int exitCode, QProcess::ExitStatus exitStatus) {
                const bool wasActiveForUid = activePrompt && activeJob.owner.uid == uid && activeRequestId > 0;
                qInfo("SDPERMISSION_HOST=ui_daemon_exited|uid=%u|code=%d|status=%d",
                      unsigned(uid), exitCode, int(exitStatus));
                if (daemons.value(uid, nullptr) == daemon) {
                    daemons.remove(uid);
                }
                if (daemon->process) {
                    daemon->process->deleteLater();
                    daemon->process = nullptr;
                }
                delete daemon;
                if (wasActiveForUid) {
                    if (activeTimeout) {
                        activeTimeout->stop();
                        activeTimeout->deleteLater();
                        activeTimeout = nullptr;
                    }
                    const int failedReq = activeRequestId;
                    (void)failedReq;
                    activeRequestId = 0;
                    spawnOneShotFallback(activeJob, activeLines);
                }
            });

        proc->start(QCoreApplication::applicationFilePath(), {QStringLiteral("--ui-daemon")});
        return daemon;
    }

    void completeActivePrompt(int code, bool normalExit) {
        if (!activePrompt) return;
        if (activeTimeout) {
            activeTimeout->stop();
            activeTimeout->deleteLater();
            activeTimeout = nullptr;
        }
        const QueuedPrompt job = activeJob;
        activePrompt = false;
        activeRequestId = 0;
        activeLines.clear();

        const bool callerValid = processMatches(job.owner)
            && fastVerifyApkDigest(job.owner.apk, job.owner.sha);
        int status = -1;
        bool stored = false;
        if (callerValid && normalExit) {
            if (code == 0 || code == 1) {
                const bool allowed = (code == 0);
                QMap<QString, QString> updates;
                for (const QString &perm : job.permissions) {
                    updates.insert(perm, allowed ? "granted" : "denied");
                }
                stored = saveDecisions(job.owner, updates);
                status = stored ? (allowed ? 1 : 0) : -1;
            } else if (code == 4) {
                status = 2;
            } else if (code == 5) {
                status = 3;
            } else {
                status = -1;
            }
        }
        qInfo("SDPERMISSION_HOST=decision|package=%s|count=%d|code=%d|status=%d|stored=%d",
              qPrintable(job.owner.package), job.permissions.size(), code, status, stored);
        replyPrompt(job, status);
        QTimer::singleShot(0, [this] { pumpQueue(); });
    }

    void spawnOneShotFallback(const QueuedPrompt &job, const QStringList &lines) {
        Prompt *child = new Prompt;
        if (!configureUserProcess(child, job.owner.uid)) {
            delete child;
            completeActivePrompt(-1, false);
            return;
        }
        QObject::connect(
            child,
            static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            child,
            [this, child](int code, QProcess::ExitStatus state) {
                child->deleteLater();
                completeActivePrompt(code, state == QProcess::NormalExit);
            });

        const QString title = QString::fromUtf8("允许“%1”访问系统权限？").arg(job.owner.label);
        const QString description = lines.join(QString::fromUtf8("\n• ")).prepend(QString::fromUtf8("• "));
        child->start(QCoreApplication::applicationFilePath(),
                     {"--prompt", title, description, job.owner.iconUrl});
        if (!child->waitForStarted(2500)) {
            child->deleteLater();
            completeActivePrompt(-1, false);
        } else {
            qInfo("SDPERMISSION_HOST=shown|mode=oneshot-fallback|package=%s|label=%s|count=%d",
                  qPrintable(job.owner.package), qPrintable(job.owner.label), job.permissions.size());
            QTimer::singleShot(65000, child, [child] { child->kill(); });
        }
    }

    void pumpQueue() {
        if (activePrompt || queue.isEmpty() || !busRef) return;
        const QueuedPrompt job = queue.takeFirst();
        if (!processMatches(job.owner) || !fastVerifyApkDigest(job.owner.apk, job.owner.sha)) {
            replyPrompt(job, -1);
            QTimer::singleShot(0, [this] { pumpQueue(); });
            return;
        }

        QStringList lines;
        for (const QString &perm : job.permissions) {
            const QString desc = supportedPermissions().value(perm);
            if (!desc.isEmpty() && !lines.contains(desc)) lines.append(desc);
        }
        if (lines.isEmpty()) {
            replyPrompt(job, 0);
            QTimer::singleShot(0, [this] { pumpQueue(); });
            return;
        }

        activePrompt = true;
        activeJob = job;
        activeLines = lines;

        if (UiDaemon *daemon = ensureUiDaemon(job.owner.uid)) {
            const int reqId = ++nextRequestId;
            activeRequestId = reqId;
            const QString title = QString::fromUtf8("允许“%1”访问系统权限？").arg(job.owner.label);
            const QString description = lines.join(QString::fromUtf8("\n• ")).prepend(QString::fromUtf8("• "));
            QJsonObject cmd;
            cmd.insert("cmd", QStringLiteral("prompt"));
            cmd.insert("id", reqId);
            cmd.insert("title", title);
            cmd.insert("description", description);
            cmd.insert("icon", job.owner.iconUrl);
            const QByteArray payload = QJsonDocument(cmd).toJson(QJsonDocument::Compact) + '\n';
            if (daemon->ready) {
                daemon->process->write(payload);
            } else {
                daemon->pendingCommand = payload;
            }
            activeTimeout = new QTimer;
            activeTimeout->setSingleShot(true);
            QObject::connect(activeTimeout, &QTimer::timeout, activeTimeout, [this, uid = job.owner.uid, reqId] {
                if (!activePrompt || activeRequestId != reqId) return;
                if (UiDaemon *d = daemons.value(uid, nullptr)) {
                    if (d->process && d->ready) {
                        QJsonObject cancelCmd;
                        cancelCmd.insert("cmd", QStringLiteral("cancel"));
                        cancelCmd.insert("id", reqId);
                        d->process->write(QJsonDocument(cancelCmd).toJson(QJsonDocument::Compact) + '\n');
                    }
                }
                completeActivePrompt(5, true);
            });
            activeTimeout->start(65000);
            return;
        }

        activeRequestId = 0;
        spawnOneShotFallback(job, lines);
    }

    void replyPrompt(const QueuedPrompt &job, int status) {
        if (!busRef) return;
        if (job.legacyBooleanReply) {
            busRef->send(job.request.createReply(status == 1 || status == 2));
        } else {
            busRef->send(job.request.createReply(status));
        }
    }

public:
    explicit Broker(QDBusConnection *bus) : busRef(bus) {}

    void prewarmActiveUserSessions() {
        const QDir runUser("/run/user");
        if (!runUser.exists()) return;
        for (const QString &entry : runUser.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            bool ok = false;
            const uint uid = entry.toUInt(&ok);
            if (ok && uid >= 1000 && userWaylandReady(static_cast<uid_t>(uid))) {
                (void)ensureUiDaemon(static_cast<uid_t>(uid));
            }
        }
    }

    bool hasReadyDaemon() const {
        for (auto it = daemons.constBegin(); it != daemons.constEnd(); ++it) {
            if (it.value() && it.value()->ready) return true;
        }
        return false;
    }

    QString introspect(const QString &) const override {
        return "<interface name='org.saildroid.Permissions'>"
               "<method name='Request'>"
               "<arg type='s' direction='in'/><arg type='s' direction='in'/>"
               "<arg type='b' direction='out'/></method>"
               "<method name='PromptBatch'>"
               "<arg type='s' direction='in'/><arg type='as' direction='in'/>"
               "<arg type='i' direction='out'/></method>"
               "<method name='GetPermissions'>"
               "<arg type='s' direction='in'/>"
               "<arg type='as' direction='out'/></method>"
               "<method name='SetPermissions'>"
               "<arg type='s' direction='in'/><arg type='as' direction='in'/><arg type='as' direction='in'/>"
               "<arg type='b' direction='out'/></method>"
               "<method name='ClearPermissions'>"
               "<arg type='s' direction='in'/>"
               "<arg type='b' direction='out'/></method>"
               "</interface>";
    }

    bool handleMessage(const QDBusMessage &request, const QDBusConnection &bus) override {
        if (request.interface() != "org.saildroid.Permissions") return false;
        const QString member = request.member();

        if (member == "Request" && request.signature() == "ss") {
            const QString package = request.arguments()[0].toString();
            const QString permission = request.arguments()[1].toString();
            Identity owner;
            if (queue.size() >= 32 || !supportedPermissions().contains(permission)
                || !identify(request, bus, package, owner)) {
                bus.send(request.createReply(false));
                return true;
            }
            request.setDelayedReply(true);
            QueuedPrompt job;
            job.request = request;
            job.owner = owner;
            job.permissions = QStringList{permission};
            job.legacyBooleanReply = true;
            job.enqueuedMs = QDateTime::currentMSecsSinceEpoch();
            queue.append(job);
            pumpQueue();
            return true;
        }

        if (member == "PromptBatch" && request.signature() == "sas") {
            const QString package = request.arguments()[0].toString();
            const QStringList rawList = request.arguments()[1].toStringList();
            Identity owner;
            QStringList filtered;
            for (const QString &perm : rawList) {
                if (supportedPermissions().contains(perm) && !filtered.contains(perm)) {
                    filtered.append(perm);
                }
            }
            if (queue.size() >= 32 || filtered.isEmpty() || !identify(request, bus, package, owner)) {
                bus.send(request.createReply(-1));
                return true;
            }
            request.setDelayedReply(true);
            QueuedPrompt job;
            job.request = request;
            job.owner = owner;
            job.permissions = filtered;
            job.legacyBooleanReply = false;
            job.enqueuedMs = QDateTime::currentMSecsSinceEpoch();
            queue.append(job);
            pumpQueue();
            return true;
        }

        if (member == "GetPermissions" && request.signature() == "s") {
            const QString package = request.arguments()[0].toString();
            Identity owner;
            QStringList out;
            if (!identifyCallerOrManager(request, bus, package, owner)) {
                bus.send(request.createReply(QVariant::fromValue(out)));
                return true;
            }
            const int lock = acquireStoreLock();
            if (lock >= 0) {
                QMap<QString, QString> values;
                if (readStoreUnlocked(owner, values)) {
                    for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
                        out.append(it.key() + "=" + it.value());
                    }
                }
                close(lock);
            }
            bus.send(request.createReply(QVariant::fromValue(out)));
            return true;
        }

        if (member == "SetPermissions" && request.signature() == "sasas") {
            const QString package = request.arguments()[0].toString();
            const QStringList keys = request.arguments()[1].toStringList();
            const QStringList vals = request.arguments()[2].toStringList();
            Identity owner;
            // Strictly restrict direct permission writes to SailDroid Manager or root CLI.
            if (keys.size() != vals.size() || keys.size() > 32
                || !identifyManagerOrRoot(request, bus, package, owner, true)) {
                bus.send(request.createReply(false));
                return true;
            }
            QMap<QString, QString> updates;
            for (int i = 0; i < keys.size(); ++i) {
                if (!supportedPermissions().contains(keys[i])) {
                    bus.send(request.createReply(false));
                    return true;
                }
                if (vals[i] != "granted" && vals[i] != "denied" && vals[i] != "default") {
                    bus.send(request.createReply(false));
                    return true;
                }
                updates.insert(keys[i], vals[i]);
            }
            const bool ok = saveDecisions(owner, updates);
            qInfo("SDPERMISSION_HOST=updated|package=%s|count=%d|ok=%d",
                  qPrintable(package), updates.size(), ok);
            bus.send(request.createReply(ok));
            return true;
        }

        if (member == "ClearPermissions" && request.signature() == "s") {
            const QString package = request.arguments()[0].toString();
            Identity owner;
            if (!identifyManagerOrRoot(request, bus, package, owner, false)) {
                bus.send(request.createReply(false));
                return true;
            }
            const bool ok = clearDecisions(package);
            qInfo("SDPERMISSION_HOST=cleared|package=%s|ok=%d",
                  qPrintable(package), ok);
            bus.send(request.createReply(ok));
            return true;
        }

        return false;
    }
};

static const char kEmbeddedPermissionPromptQml[] = R"QML(import QtQuick 2.6
import Sailfish.Silica 1.0
import Sailfish.Lipstick 1.0

SystemDialog {
    id: dialog

    property int activeRequestId: 0
    property string promptTitle: requestApplication
    property string promptDescription: requestDescription
    property string promptIcon: requestIcon

    autoDismiss: true
    contentHeight: content.height

    function present(reqId, title, desc, icon) {
        activeRequestId = reqId
        promptTitle = title
        promptDescription = desc
        promptIcon = icon
        timeoutTimer.restart()
        dialog.activate()
        if (decision.daemonMode) {
            decision.reportShown(reqId)
        }
    }

    function complete(code) {
        if (activeRequestId <= 0) {
            return
        }
        var reqId = activeRequestId
        activeRequestId = 0
        timeoutTimer.stop()
        if (decision.daemonMode) {
            dialog.dismiss()
            decision.reportResult(reqId, code)
        } else {
            decision.finishResult(code)
        }
    }

    onDismissed: complete(5)

    Connections {
        target: decision
        onPromptRequested: dialog.present(requestId, title, description, icon)
        onPromptCanceled: {
            if (dialog.activeRequestId === requestId) {
                dialog.activeRequestId = 0
                timeoutTimer.stop()
                dialog.dismiss()
            }
        }
    }

    Component.onCompleted: {
        if (!decision.daemonMode) {
            dialog.present(1, requestApplication, requestDescription, requestIcon)
        }
    }

    Timer {
        id: timeoutTimer
        interval: 60000
        repeat: false
        onTriggered: dialog.complete(5)
    }

    Column {
        id: content

        width: parent.width
        topPadding: Math.max(Theme.paddingLarge * 3,
                             (dialog.orientation === Qt.PortraitOrientation
                              && Screen.topCutout && Screen.topCutout.height > 0)
                             ? Screen.topCutout.height + Theme.paddingSmall : 0)
        bottomPadding: Theme.paddingLarge

        Image {
            visible: dialog.promptIcon !== ""
            width: visible ? Theme.iconSizeExtraLarge : 0
            height: visible ? Theme.iconSizeExtraLarge : 0
            anchors.horizontalCenter: parent.horizontalCenter
            horizontalAlignment: Image.AlignHCenter
            verticalAlignment: Image.AlignVCenter
            fillMode: Image.PreserveAspectFit
            sourceSize.width: Theme.iconSizeExtraLarge
            sourceSize.height: Theme.iconSizeExtraLarge
            source: dialog.promptIcon
        }

        SystemDialogHeader {
            topPadding: 2 * Theme.paddingLarge
            title: dialog.promptTitle
            description: dialog.promptDescription
        }

        Column {
            width: parent.width

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "始终允许"
                onClicked: dialog.complete(0)
            }

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "仅本次允许"
                onClicked: dialog.complete(4)
            }

            SystemDialogTextButton {
                width: parent.width
                bottomPadding: topPadding
                text: "拒绝"
                onClicked: dialog.complete(1)
            }
        }
    }
}
)QML";

static void loadPermissionPromptQml(QQmlApplicationEngine &engine) {
    const QString localPath =
        QCoreApplication::applicationDirPath() + "/../share/permissions/PermissionPrompt.qml";
    if (QFile::exists(localPath)) {
        engine.load(QUrl::fromLocalFile(localPath));
    } else {
        engine.loadData(QByteArray::fromRawData(kEmbeddedPermissionPromptQml,
                                                sizeof(kEmbeddedPermissionPromptQml) - 1),
                        QUrl(QStringLiteral("qrc:/saildroid/PermissionPrompt.qml")));
    }
}

static int runUiDaemon(int argc, char **argv) {
    if (geteuid() == 0) return 2;
    const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    }
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQmlApplicationEngine engine;
    Decision decision(true);
    engine.rootContext()->setContextProperty("decision", &decision);
    engine.rootContext()->setContextProperty("requestApplication", QString());
    engine.rootContext()->setContextProperty("requestDescription", QString());
    engine.rootContext()->setContextProperty("requestIcon", QString());
    loadPermissionPromptQml(engine);
    if (engine.rootObjects().isEmpty()) {
        const char failMsg[] = "{\"ready\":false}\n";
        (void)std::fwrite(failMsg, 1, sizeof(failMsg) - 1, stdout);
        std::fflush(stdout);
        return 2;
    }

    QByteArray stdinBuf;
    QSocketNotifier notifier(STDIN_FILENO, QSocketNotifier::Read);
    decision.setStdinCallback([&app, &decision, &stdinBuf, &notifier] {
        char chunk[4096];
        for (;;) {
            const ssize_t n = read(STDIN_FILENO, chunk, sizeof(chunk));
            if (n > 0) {
                stdinBuf.append(chunk, static_cast<int>(n));
            } else if (n == 0) {
                notifier.setEnabled(false);
                app.quit();
                return;
            } else if (errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        int nl = -1;
        while ((nl = stdinBuf.indexOf('\n')) >= 0) {
            const QByteArray line = stdinBuf.left(nl).trimmed();
            stdinBuf.remove(0, nl + 1);
            if (line.isEmpty()) continue;
            const QJsonObject obj = QJsonDocument::fromJson(line).object();
            const QString cmd = obj.value("cmd").toString(QString());
            const int id = obj.value("id").toInt();
            if (cmd == "prompt" && id > 0) {
                decision.requestPrompt(id, obj.value("title").toString(QString()),
                                       obj.value("description").toString(QString()),
                                       obj.value("icon").toString(QString()));
            } else if (cmd == "cancel" && id > 0) {
                decision.cancelPrompt(id);
            }
        }
    });
    QObject::connect(&notifier, SIGNAL(activated(int)), &decision, SLOT(onStdinReady(int)));

    const char readyMsg[] = "{\"ready\":true}\n";
    (void)std::fwrite(readyMsg, 1, sizeof(readyMsg) - 1, stdout);
    std::fflush(stdout);
    return app.exec();
}

int main(int argc, char **argv) {
    if (argc == 2 && QByteArray(argv[1]) == "--ui-daemon") {
        return runUiDaemon(argc, argv);
    }
    if ((argc == 4 || argc == 5) && QByteArray(argv[1]) == "--prompt") {
        if (geteuid() == 0) return 2;
        QGuiApplication app(argc, argv);
        QQmlApplicationEngine engine;
        Decision decision(false);
        engine.rootContext()->setContextProperty("decision", &decision);
        engine.rootContext()->setContextProperty("requestApplication", QString::fromUtf8(argv[2]));
        engine.rootContext()->setContextProperty("requestDescription", QString::fromUtf8(argv[3]));
        engine.rootContext()->setContextProperty("requestIcon",
                                                 argc == 5 ? QString::fromUtf8(argv[4]) : QString());
        loadPermissionPromptQml(engine);
        return engine.rootObjects().isEmpty() ? 2 : app.exec();
    }
    QCoreApplication app(argc, argv);
    if (geteuid() != 0) return 2;
    loadPersistedDigestCache();
    QDBusConnection bus = QDBusConnection::systemBus();
    Broker broker(&bus);
    if (!bus.registerService("org.saildroid.Permissions")
        || !bus.registerVirtualObject("/org/saildroid/Permissions", &broker)) {
        return 3;
    }

    DigestPrewarmThread *prewarm = new DigestPrewarmThread;
    QObject::connect(prewarm, &QThread::finished, prewarm, &QObject::deleteLater);
    QTimer::singleShot(50, [prewarm] { prewarm->start(); });

    QTimer *sessionWatcher = new QTimer(&app);
    QObject::connect(sessionWatcher, &QTimer::timeout, [&broker, sessionWatcher] {
        broker.prewarmActiveUserSessions();
        if (broker.hasReadyDaemon() && sessionWatcher->interval() < 15000) {
            sessionWatcher->setInterval(15000);
        }
    });
    sessionWatcher->start(2000);
    QTimer::singleShot(80, [&broker] { broker.prewarmActiveUserSessions(); });

    return app.exec();
}
