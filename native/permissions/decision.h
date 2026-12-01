#include <QObject>
#include <QCoreApplication>

class Decision : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE void finish(bool allowed) { QCoreApplication::exit(allowed ? 0 : 1); }
    Q_INVOKABLE void finishResult(int exitCode) { QCoreApplication::exit(exitCode); }
};
