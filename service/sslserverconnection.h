#ifndef SSLSERVERCONNECTION_H
#define SSLSERVERCONNECTION_H

#include <QMap>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QSystemTrayIcon>
#include <QtCore/QEvent>
#include <QtGui/QShowEvent>
#include <QtGui/QMovie>
#include <QtCore/qstack.h>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore\qthread.h>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QSslSocket>

#include "srvcli.h"

class OpenVpn;

class SslServerConnection : public QThread
{
    Q_OBJECT
public:
    SslServerConnection(quint16 socket, QObject *parent = 0);
    ~SslServerConnection();

    const quint64 threadId () const;
    void run ();
    void setId(quint32 id);
    quint32 getId();
    void setName(QString name);
    QString getName();
    OpenVpn *foundItemInList (const int &id);
    SrvCLI * srvcli()
    {
        return this->_srvCLI;
    }

    enum ConfigPathTypes {
        CA,
        CERT,
        EXTRA_CERTS,
        KEY,
        AUTH,
        DH,
        SECRET,
        TLS_AUTH,
        PKCS12,
        TLS_CRYPT
    };

public slots:
    void slotAcceptedClient();
    void slotStartRead();
    void slotConnectionClosed();
    void slotError(QAbstractSocket::SocketError err);
    void removeItemFromList (int id);
    void recDig (int id);

private:
    bool readRoamingInventory(
        const QString &userSid,
        QMap<qint32, QString> &checksums);
    static bool findProfilesMissingChecksums(const QString &userSid, const QList<qint32> &profileIds,
                                             QList<qint32> &missingProfileIds);
    static bool isChecksumInventoryPending();
    QMap<qint32, QString> collectMissingChecksums(
        const QString &inventorySid);
    void initMissingChecksums(const QString &inventorySid);

    qint64 blockSize;
    QSslSocket *socket;
    quint32 id;
    quint64 _threadId;
    QString name;

    static quint64 internalId;    

    SrvCLI * _srvCLI;

    QList<QPair<int, OpenVpn*>> vpnList;

    QString rewriteConfigPath (QString origin, QString newPathDirectory, ConfigPathTypes type);

signals:
    void connectionIsClosed ();
};

#endif // SSLSERVERCONNECTION_H
