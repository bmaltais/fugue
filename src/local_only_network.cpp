#include "local_only_network.h"

#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QQmlEngine>
#include <QQmlNetworkAccessManagerFactory>

namespace fugue {
namespace {

// A reply that has already failed: nothing was sent.
class RefusedReply : public QNetworkReply {
public:
    RefusedReply(const QNetworkRequest &request, QNetworkAccessManager::Operation operation, QObject *parent) : QNetworkReply(parent) {
        setRequest(request);
        setUrl(request.url());
        setOperation(operation);
        setError(QNetworkReply::ProtocolUnknownError, QStringLiteral("Fugue's windows load no address from the network"));
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QMetaObject::invokeMethod(
            this,
            [this] {
                emit errorOccurred(QNetworkReply::ProtocolUnknownError);
                setFinished(true);
                emit finished();
            },
            Qt::QueuedConnection);
    }
    void abort() override {}

protected:
    qint64 readData(char *, qint64) override { return -1; }
};

class LocalOnlyManager : public QNetworkAccessManager {
public:
    using QNetworkAccessManager::QNetworkAccessManager;

protected:
    QNetworkReply *createRequest(Operation operation, const QNetworkRequest &request, QIODevice *body) override {
        const QString scheme = request.url().scheme().toLower();
        if (scheme == QLatin1String("file") || scheme == QLatin1String("data") || scheme == QLatin1String("qrc"))
            return QNetworkAccessManager::createRequest(operation, request, body);
        return new RefusedReply(request, operation, this);
    }
};

class LocalOnlyFactory : public QQmlNetworkAccessManagerFactory {
public:
    QNetworkAccessManager *create(QObject *parent) override { return new LocalOnlyManager(parent); }
};

} // namespace

void useLocalOnlyNetwork(QQmlEngine &engine) {
    static LocalOnlyFactory factory; // the engine does not own it, and every engine of the process may use it
    engine.setNetworkAccessManagerFactory(&factory);
}

} // namespace fugue
