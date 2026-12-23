#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QSocketNotifier>
#include <QString>
#include <initializer_list>
#include <utility>

// Sailfish OS ships Qt 5.6.3 while build containers may ship Qt 5.15+.
// Keep all dynamic QtCore symbols strictly within the Qt 5.6 ABI:
//   - Avoid QSocketNotifier::activated(QSocketDescriptor, Type, QPrivateSignal) (Qt 5.15)
//   - Avoid QJsonObject/QJsonArray initializer_list & move constructors (Qt 5.10)
//   - Avoid 0-arg QJsonValue::toString() (Qt 5.10; Qt 5.6 only exports toString(const QString &))
struct SdJsonField {
    QString key;
    QJsonValue val;
    SdJsonField(const char *k, const QJsonValue &v) : key(QString::fromLatin1(k)), val(v) {}
    SdJsonField(const QString &k, const QJsonValue &v) : key(k), val(v) {}
};

static inline QJsonObject sdJsonObj(std::initializer_list<SdJsonField> fields) {
    QJsonObject out;
    for (const auto &f : fields) out.insert(f.key, f.val);
    return out;
}

static inline QJsonArray sdJsonArr(std::initializer_list<QJsonValue> items) {
    QJsonArray out;
    for (const auto &v : items) out.append(v);
    return out;
}

static inline QString sdJsonStr(const QJsonValue &v) {
    return v.toString(QString());
}
