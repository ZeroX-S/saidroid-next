#include <QObject>
#include <QCoreApplication>

class Decision : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE void finish(bool allowed) { QCoreApplication::exit(allowed ? 0 : 1); }
};
