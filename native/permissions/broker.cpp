#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QRegExp>
#include <QSaveFile>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <cerrno>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/file.h>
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

struct StatDigestEntry {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;
    QString sha256;
};

static QMap<QString, StatDigestEntry> g_digestCache;

static QString cachedDigest(const QString &path) {
    const QByteArray encoded = path.toLocal8Bit();
    const int fd = open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return QString();
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return QString();
    }
    auto it = g_digestCache.find(path);
    if (it != g_digestCache.end() && it->dev == st.st_dev && it->ino == st.st_ino
        && it->size == st.st_size && it->mtimeSec == st.st_mtim.tv_sec
        && it->mtimeNsec == st.st_mtim.tv_nsec) {
        close(fd);
        return it->sha256;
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
    if (g_digestCache.size() >= 128) g_digestCache.clear();
    StatDigestEntry entry;
    entry.dev = st.st_dev;
    entry.ino = st.st_ino;
    entry.size = st.st_size;
    entry.mtimeSec = st.st_mtim.tv_sec;
    entry.mtimeNsec = st.st_mtim.tv_nsec;
    entry.sha256 = result;
    g_digestCache.insert(path, entry);
    return result;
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
    return QRegExp("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+").exactMatch(package)
        && package != "android" && !package.startsWith("org.saildroid.");
}

static bool trustedDirectory(const QString &path) {
    struct stat status;
    return lstat(path.toLocal8Bit().constData(), &status) == 0 && S_ISDIR(status.st_mode)
        && status.st_uid == 0 && !(status.st_mode & 0022);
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
    const QRegExp hex64("^[0-9a-f]{64}$");
    for (const QJsonValue &entry : arr) {
        const QString s = entry.toString().trimmed().toLower();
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
    owner.sha = cachedDigest(owner.apk);
    if (owner.sha.size() != 64 || owner.sha != app["apkSha256"].toString(QString())) return false;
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
    owner.root = QFileInfo("/home/art/current").canonicalFilePath();
    if (!owner.root.startsWith("/opt/saildroid/releases/")) return false;
    const QString boot = QString::fromLatin1(readAllBytes("/proc/sys/kernel/random/boot_id")).trimmed();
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
        targetOwner.root = QFileInfo("/home/art/current").canonicalFilePath();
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

struct QueuedPrompt {
    QDBusMessage request;
    Identity owner;
    QStringList permissions;
    bool legacyBooleanReply = false;
};

class Broker : public QDBusVirtualObject {
    bool activePrompt = false;
    QList<QueuedPrompt> queue;
    QDBusConnection *busRef = nullptr;

    void pumpQueue() {
        if (activePrompt || queue.isEmpty() || !busRef) return;
        const QueuedPrompt job = queue.takeFirst();
        if (!processMatches(job.owner) || cachedDigest(job.owner.apk) != job.owner.sha) {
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

        passwd *pw = getpwuid(job.owner.uid);
        if (!pw) {
            replyPrompt(job, -1);
            QTimer::singleShot(0, [this] { pumpQueue(); });
            return;
        }

        activePrompt = true;
        Prompt *child = new Prompt;
        child->uid = job.owner.uid;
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
        env.insert("XDG_RUNTIME_DIR", "/run/user/" + QString::number(job.owner.uid));
        env.insert("DBUS_SESSION_BUS_ADDRESS",
                   "unix:path=/run/user/" + QString::number(job.owner.uid) + "/dbus/user_bus_socket");
        env.insert("WAYLAND_DISPLAY", "../../display/wayland-0");
        env.insert("QT_QPA_PLATFORM", "wayland");
        env.insert("EGL_PLATFORM", "wayland");
        env.insert("HYBRIS_EGLPLATFORM", "wayland");
        child->setProcessEnvironment(env);

        QObject::connect(
            child,
            static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            child,
            [this, child, job](int code, QProcess::ExitStatus state) {
                const bool callerValid = processMatches(job.owner)
                    && cachedDigest(job.owner.apk) == job.owner.sha;
                int status = -1;
                bool stored = false;
                if (callerValid && state == QProcess::NormalExit) {
                    if (code == 0 || code == 1) {
                        const bool allowed = (code == 0);
                        QMap<QString, QString> updates;
                        for (const QString &perm : job.permissions) {
                            updates.insert(perm, allowed ? "granted" : "denied");
                        }
                        stored = saveDecisions(job.owner, updates);
                        status = stored ? (allowed ? 1 : 0) : -1;
                    } else if (code == 4) {
                        // Granted once for the current app session without permanent store write.
                        status = 2;
                    } else if (code == 5) {
                        // Dismissed / canceled without permanent denial (distinct from explicit deny=0).
                        status = 3;
                    } else {
                        status = -1;
                    }
                }
                qInfo("SDPERMISSION_HOST=decision|package=%s|count=%d|code=%d|status=%d|stored=%d",
                      qPrintable(job.owner.package), job.permissions.size(), code, status, stored);
                replyPrompt(job, status);
                activePrompt = false;
                child->deleteLater();
                QTimer::singleShot(0, [this] { pumpQueue(); });
            });

        const QString title = QString::fromUtf8("允许“%1”访问系统权限？").arg(job.owner.label);
        const QString description = lines.join(QString::fromUtf8("\n• ")).prepend(QString::fromUtf8("• "));
        child->start(QCoreApplication::applicationFilePath(),
                     {"--prompt", title, description, job.owner.iconUrl});
        if (!child->waitForStarted(2500)) {
            replyPrompt(job, -1);
            activePrompt = false;
            child->deleteLater();
            QTimer::singleShot(0, [this] { pumpQueue(); });
        } else {
            qInfo("SDPERMISSION_HOST=shown|package=%s|label=%s|count=%d",
                  qPrintable(job.owner.package), qPrintable(job.owner.label), job.permissions.size());
            QTimer::singleShot(65000, child, [child] { child->kill(); });
        }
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

int main(int argc, char **argv) {
    if ((argc == 4 || argc == 5) && QByteArray(argv[1]) == "--prompt") {
        if (geteuid() == 0) return 2;
        QGuiApplication app(argc, argv);
        QQmlApplicationEngine engine;
        Decision decision;
        engine.rootContext()->setContextProperty("decision", &decision);
        engine.rootContext()->setContextProperty("requestApplication", QString::fromUtf8(argv[2]));
        engine.rootContext()->setContextProperty("requestDescription", QString::fromUtf8(argv[3]));
        engine.rootContext()->setContextProperty("requestIcon",
                                                 argc == 5 ? QString::fromUtf8(argv[4]) : QString());
        engine.load(QUrl::fromLocalFile(
            QCoreApplication::applicationDirPath() + "/../share/permissions/PermissionPrompt.qml"));
        return engine.rootObjects().isEmpty() ? 2 : app.exec();
    }
    QCoreApplication app(argc, argv);
    if (geteuid() != 0) return 2;
    QDBusConnection bus = QDBusConnection::systemBus();
    Broker broker(&bus);
    if (!bus.registerService("org.saildroid.Permissions")
        || !bus.registerVirtualObject("/org/saildroid/Permissions", &broker)) {
        return 3;
    }
    return app.exec();
}
