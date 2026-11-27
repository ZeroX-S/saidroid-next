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
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QRegExp>
#include <QSaveFile>
#include <QTimer>
#include <grp.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include "decision.h"

static QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
static QString digest(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) hash.addData(file.read(1024 * 1024));
    return QString::fromLatin1(hash.result().toHex());
}
static QMap<QString, QString> permissions() {
    return {{"android.permission.CAMERA", QString::fromUtf8("使用摄像头拍摄照片和视频")},
            {"android.permission.RECORD_AUDIO", QString::fromUtf8("使用麦克风录音")},
            {"android.permission.READ_EXTERNAL_STORAGE", QString::fromUtf8("读取共享照片和文件")},
            {"android.permission.WRITE_EXTERNAL_STORAGE", QString::fromUtf8("写入共享文件")}};
}
static bool trustedDirectory(const QString &path) {
    struct stat status;
    return lstat(path.toLocal8Bit().constData(), &status) == 0 && S_ISDIR(status.st_mode)
        && status.st_uid == 0 && !(status.st_mode & 0022);
}
struct Identity {
    QString package, apk, sha, root;
    uint pid = 0;
    uid_t uid = 0;
    qulonglong start = 0;
};
static bool processMatches(const Identity &owner) {
    const QString proc = "/proc/" + QString::number(owner.pid);
    struct stat status;
    if (stat(proc.toLocal8Bit().constData(), &status) || status.st_uid != owner.uid) return false;
    const QByteArray raw = read(proc + "/stat");
    const QList<QByteArray> fields = raw.mid(raw.lastIndexOf(") ") + 2).simplified().split(' ');
    return fields.size() > 19 && fields[0] != "Z" && fields[0] != "X"
        && fields[19].toULongLong() == owner.start
        && QFileInfo(proc + "/exe").canonicalFilePath() == owner.root + "/libexec/saildroid-host";
}
static bool identify(const QDBusMessage &message, const QDBusConnection &bus,
                     const QString &package, Identity &owner) {
    if (!QRegExp("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+").exactMatch(package)) return false;
    const auto pid = bus.interface()->servicePid(message.service());
    const auto uid = bus.interface()->serviceUid(message.service());
    if (!pid.isValid() || !uid.isValid() || uid.value() < 1000) return false;
    owner.package = package; owner.pid = pid.value(); owner.uid = uid.value();
    owner.root = QFileInfo("/home/art/current").canonicalFilePath();
    if (!owner.root.startsWith("/opt/saildroid/releases/")) return false;
    const QString boot = QString::fromLatin1(read("/proc/sys/kernel/random/boot_id")).trimmed();
    const QDir states("/run/user/" + QString::number(owner.uid) + "/saildroid");
    bool found = false;
    for (const QString &entry : states.entryList({package + "*.json"}, QDir::Files)) {
        QJsonObject record = QJsonDocument::fromJson(read(states.filePath(entry))).object();
        if (record["pid"].toInt() != int(owner.pid) || record["package"].toString() != package
            || record["boot"].toString() != boot || record["component"].toString() != owner.root) continue;
        owner.start = qulonglong(record["start_ticks"].toDouble());
        found = processMatches(owner);
        if (found) break;
    }
    const QString folder = "/home/art/apps/" + package;
    const QJsonObject app = QJsonDocument::fromJson(read(folder + "/record.json")).object();
    const QFileInfo apk(app["apk"].toString());
    owner.apk = apk.canonicalFilePath();
    if (!found || app["package"].toString() != package || !apk.isFile()
        || apk.isSymLink() || !owner.apk.startsWith(folder + "/versions/")) return false;
    owner.sha = digest(owner.apk);
    return owner.sha.size() == 64 && owner.sha == app["apkSha256"].toString();
}
static bool save(const Identity &owner, const QString &permission, bool allowed) {
    const QString directory = "/var/lib/saildroid-app-permissions";
    for (const QString &parent : {QString("/"), QString("/var"), QString("/var/lib")})
        if (!trustedDirectory(parent)) return false;
    if (!QFileInfo::exists(directory) && !QDir().mkdir(directory)) return false;
    if (!trustedDirectory(directory)) return false;
    const int lock = open((directory + "/.lock").toLocal8Bit().constData(),
                          O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    if (lock < 0) return false;
    struct stat status;
    if (fstat(lock, &status) || !S_ISREG(status.st_mode) || status.st_uid || status.st_mode & 0022
        || flock(lock, LOCK_EX)) { close(lock); return false; }
    const QString path = directory + "/" + owner.package + ".properties";
    QMap<QString, QString> values;
    if (QFileInfo(path).exists() || QFileInfo(path).isSymLink()) {
        if (lstat(path.toLocal8Bit().constData(), &status) || !S_ISREG(status.st_mode)
            || status.st_uid || status.st_mode & 0022) { close(lock); return false; }
        for (const QByteArray &row : read(path).split('\n')) {
            int divider = row.indexOf('=');
            if (divider > 0) values[QString::fromUtf8(row.left(divider))] = QString::fromUtf8(row.mid(divider + 1));
        }
        if (values["package"] != owner.package || values["apk.sha256"] != owner.sha) values.clear();
    }
    values["package"] = owner.package; values["apk.sha256"] = owner.sha;
    values[permission] = allowed ? "granted" : "denied";
    QSaveFile file(path);
    bool ok = file.open(QIODevice::WriteOnly);
    if (ok) {
        file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther);
        for (auto entry = values.constBegin(); entry != values.constEnd(); ++entry)
            file.write((entry.key() + "=" + entry.value() + "\n").toUtf8());
        ok = file.commit();
    }
    close(lock);
    return ok;
}
class Prompt : public QProcess {
    void setupChildProcess() override {
        passwd *account = getpwuid(uid);
        if (!account || initgroups(account->pw_name, account->pw_gid) || setgid(account->pw_gid) || setuid(uid)) _exit(125);
    }
public:
    uid_t uid = 0;
};
class Broker : public QDBusVirtualObject {
    bool busy = false;
public:
    QString introspect(const QString &) const override {
        return "<interface name='org.saildroid.Permissions'><method name='Request'>"
               "<arg type='s' direction='in'/><arg type='s' direction='in'/>"
               "<arg type='b' direction='out'/></method></interface>";
    }
    bool handleMessage(const QDBusMessage &request, const QDBusConnection &bus) override {
        if (request.interface() != "org.saildroid.Permissions" || request.member() != "Request"
            || request.signature() != "ss") return false;
        const QString package = request.arguments()[0].toString(), permission = request.arguments()[1].toString();
        Identity owner;
        if (busy || !permissions().contains(permission) || !identify(request, bus, package, owner)) {
            bus.send(request.createReply(false));
            return true;
        }
        request.setDelayedReply(true);
        busy = true;
        auto child = new Prompt;
        child->uid = owner.uid;
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin:/bin");
        env.insert("HOME", QString::fromLocal8Bit(getpwuid(owner.uid)->pw_dir));
        env.insert("XDG_RUNTIME_DIR", "/run/user/" + QString::number(owner.uid));
        env.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=/run/user/" + QString::number(owner.uid) + "/dbus/user_bus_socket");
        env.insert("WAYLAND_DISPLAY", "../../display/wayland-0");
        env.insert("QT_QPA_PLATFORM", "wayland");
        env.insert("EGL_PLATFORM", "wayland"); env.insert("HYBRIS_EGLPLATFORM", "wayland");
        child->setProcessEnvironment(env);
        QObject::connect(child, static_cast<void(QProcess::*)(int,QProcess::ExitStatus)>(&QProcess::finished),
            child, [=](int code, QProcess::ExitStatus state) {
                const bool valid = processMatches(owner) && digest(owner.apk) == owner.sha;
                const bool decision = state == QProcess::NormalExit && code == 0;
                const bool stored = valid && state == QProcess::NormalExit && (code == 0 || code == 1)
                    && save(owner, permission, decision);
                qInfo("SDPERMISSION_HOST=decision|package=%s|permission=%s|allowed=%d|stored=%d",
                      qPrintable(package), qPrintable(permission), decision, stored);
                bus.send(request.createReply(stored && decision));
                busy = false; child->deleteLater();
            });
        child->start(QCoreApplication::applicationFilePath(), {"--prompt", owner.package, permissions()[permission]});
        if (!child->waitForStarted(2000)) {
            bus.send(request.createReply(false)); busy = false; child->deleteLater();
        } else {
            qInfo("SDPERMISSION_HOST=shown|package=%s|permission=%s", qPrintable(package), qPrintable(permission));
            QTimer::singleShot(65000, child, [child] { child->kill(); });
        }
        return true;
    }
};
int main(int argc, char **argv) {
    if (argc == 4 && QByteArray(argv[1]) == "--prompt") {
        if (geteuid() == 0) return 2;
        QGuiApplication app(argc, argv);
        QQmlApplicationEngine engine;
        Decision decision;
        engine.rootContext()->setContextProperty("decision", &decision);
        engine.rootContext()->setContextProperty("requestApplication", QString::fromUtf8(argv[2]));
        engine.rootContext()->setContextProperty("requestDescription", QString::fromUtf8(argv[3]));
        engine.load(QUrl::fromLocalFile(QCoreApplication::applicationDirPath() + "/../share/permissions/PermissionPrompt.qml"));
        return engine.rootObjects().isEmpty() ? 2 : app.exec();
    }
    QCoreApplication app(argc, argv);
    if (geteuid() != 0) return 2;
    Broker broker;
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.registerService("org.saildroid.Permissions")
        || !bus.registerVirtualObject("/org/saildroid/Permissions", &broker)) return 3;
    return app.exec();
}
