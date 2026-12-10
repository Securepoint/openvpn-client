#include "sslserverconnection.h"
#include "sslserver.h"
#include <QtNetwork/QSslKey>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QTextStream>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtCore/qt_windows.h>
#include <sddl.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <wtsapi32.h>
#include <cstring>
#include <limits>

#include "debug.h"
#include "openvpn.h"
#include "srvcli.h"
#include "tapdriver.h"
#include "service.h"

#include <QUuid>
#include <QtNetwork/QHostAddress>
#include <QRegularExpression>
#include <QUrl>

extern bool g_bPortable;

// Remove the machine-wide marker without changing any stored profile checksums.
static bool clearChecksumInventoryPending()
{
    QSettings registry(
        QSettings::NativeFormat,
        QSettings::SystemScope,
        "Securepoint",
        "SSLVPN");

    registry.remove(QStringLiteral("ChecksumInventoryPending"));
    registry.sync();

    return registry.status() == QSettings::NoError;
}

// Select the first logged-on session with this SID. A match does not authenticate the OPEN sender.
static HANDLE getUserToken(const QString &requestedSid)
{
    PSID targetSid = nullptr;

    if (!ConvertStringSidToSidW(
            reinterpret_cast<LPCWSTR>(requestedSid.utf16()),
            &targetSid))
        return nullptr;

    const auto freeSid = qScopeGuard([&] {
        LocalFree(targetSid);
    });

    PWTS_SESSION_INFOW sessions = nullptr;
    DWORD sessionCount = 0;

    if (!WTSEnumerateSessionsW(
            WTS_CURRENT_SERVER_HANDLE,
            0, 1, &sessions, &sessionCount))
        return nullptr;

    const auto freeSessions = qScopeGuard([&] {
        WTSFreeMemory(sessions);
    });

    for (DWORD i = 0; i < sessionCount; ++i) {
        const auto &session = sessions[i];

        if (session.SessionId == 0 || session.State == WTSListen)
            continue;

        HANDLE token = nullptr;

        if (!WTSQueryUserToken(session.SessionId, &token))
            continue;

        alignas(TOKEN_USER)
            BYTE tokenInfo[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];

        DWORD tokenInfoSize = 0;

        if (GetTokenInformation(token, TokenUser,
                                tokenInfo, sizeof(tokenInfo),
                                &tokenInfoSize)) {

            const auto *tokenUser =
                reinterpret_cast<const TOKEN_USER *>(tokenInfo);

            if (EqualSid(targetSid, tokenUser->User.Sid))
                return token;
        }

        CloseHandle(token);
    }

    return nullptr;
}

// Resolve Roaming for the selected user, including folder redirection, not for LocalSystem.
static QString getRoamingAppDataPath(HANDLE userToken)
{
    if (!userToken)
        return {};

    PWSTR path = nullptr;

    const HRESULT result = SHGetKnownFolderPath(
        FOLDERID_RoamingAppData,
        KF_FLAG_DONT_VERIFY,
        userToken,
        &path
    );

    QString roamingPath;

    if (SUCCEEDED(result) && path)
        roamingPath = QString::fromWCharArray(path);

    CoTaskMemFree(path);

    return roamingPath;
}

// Hash the UTF-8 configuration text in the same format as the stored approval.
// OPEN supplies the text directly; inventory prepares it from a file first.
static QString configChecksum(const QString &configContent)
{
    return QString::fromLatin1(QCryptographicHash::hash(configContent.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// The SQLite vpn-config column contains a legacy-encoded path, not the configuration
// text. Decoding it recovers a path for inventory; it does not make that path trusted.
static QString decodeProfilePath(const QString &encodedPath)
{
    // AES-CBC requires whole blocks. Bound the input and round-trip the hex because
    // QByteArray::fromHex() otherwise silently skips characters that are not hex digits.
    constexpr DWORD blockSize = 16;
    if (encodedPath.isEmpty() || encodedPath.size() > 262144 || encodedPath.size() % (2 * blockSize) != 0)
        return {};
    const QByteArray hex = encodedPath.toLatin1();
    QByteArray data = QByteArray::fromHex(hex);
    if (data.toHex() != hex.toLower())
        return {};

    // Use a temporary provider context so inventory never creates a key container.
    HCRYPTPROV provider = 0;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return {};
    const auto releaseProvider = qScopeGuard([&] { CryptReleaseContext(provider, 0); });

    // Match the client's legacy AES-128 key and IV byte for byte. The decoder runs
    // unattended in the service, so failures return an empty path instead of showing UI.
    struct {
        BLOBHEADER header;
        DWORD keyLength;
        BYTE key[blockSize];
    } keyBlob = {{PLAINTEXTKEYBLOB, CUR_BLOB_VERSION, 0, CALG_AES_128}, blockSize, {}};
    std::memcpy(keyBlob.key, "aes128-cbc-pkcs7", blockSize);
    const BYTE iv[blockSize + 1] = "mbm<pkms7<sn93<s";

    HCRYPTKEY key = 0;
    if (!CryptImportKey(provider, reinterpret_cast<const BYTE *>(&keyBlob), sizeof(keyBlob), 0, 0, &key))
        return {};
    const auto releaseKey = qScopeGuard([&] { CryptDestroyKey(key); });

    // Mark this as the final block so CryptoAPI removes the padding and reports the
    // actual UTF-8 path length, rather than the size of the ciphertext buffer.
    const DWORD mode = CRYPT_MODE_CBC;
    DWORD length = static_cast<DWORD>(data.size());
    if (!CryptSetKeyParam(key, KP_MODE, reinterpret_cast<const BYTE *>(&mode), 0)
        || !CryptSetKeyParam(key, KP_IV, iv, 0)
        || !CryptDecrypt(key, 0, TRUE, 0, reinterpret_cast<BYTE *>(data.data()), &length))
        return {};
    return QString::fromUtf8(data.constData(), static_cast<int>(length));
}

// Called while impersonating the selected user. An empty result means the file
// could not be inventoried; it does not mean an empty file was hashed.
static QString readConfigChecksum(const QString &root, const QString &path)
{
    // Check the cleaned path before querying file metadata. Require the directory
    // separator in the prefix, and reject embedded NULs and alternate data streams.
    const QString cleanPath = QDir::cleanPath(QDir::fromNativeSeparators(path));
    const QString prefix = root + QLatin1Char('/');
    if (root.isEmpty() || path.contains(QChar::Null) || !cleanPath.startsWith(prefix, Qt::CaseInsensitive)
        || cleanPath.mid(prefix.size()).contains(QLatin1Char(':'))
        || !cleanPath.endsWith(QStringLiteral(".ovpn"), Qt::CaseInsensitive))
        return {};

    // Check the resolved path as well, since checking the supplied string alone
    // cannot detect a file or directory link that points outside the inventory root.
    const QFileInfo fileInfo(cleanPath);
    const QString canonicalPath = fileInfo.canonicalFilePath();
    if (!canonicalPath.startsWith(prefix) || fileInfo.isSymLink() || !fileInfo.isFile())
        return {};

    // Bound the read before decoding text. Reading one extra byte distinguishes an
    // exactly 4 MiB file from a file that exceeds the limit, even if it has grown.
    constexpr qint64 maxConfigSize = 4 * 1024 * 1024;
    QFile config(canonicalPath);

    if (!config.open(QIODevice::ReadOnly))
        return {};

    QByteArray data = config.read(maxConfigSize + 1);
    if (config.error() != QFileDevice::NoError || !config.atEnd() || data.size() > maxConfigSize)
        return {};

    // Match the client's file-based checksum: trim each line and append LF, regardless
    // of the file's line endings. An empty file normalizes to a single LF.
    QTextStream stream(&data, QIODevice::ReadOnly);
    QString normalized;
    do {
        normalized += stream.readLine().trimmed() + QLatin1Char('\n');
    } while (!stream.atEnd());
    return configChecksum(normalized);
}

// Read the profile database and configuration files under the selected user's token.
// The resulting hashes describe user-writable files and are not administrative approvals.
bool SslServerConnection::readRoamingInventory(
    const QString &userSid,
    QMap<qint32, QString> &checksums)
{
    HANDLE userToken = getUserToken(userSid);

    if (!userToken)
        return false;

    const auto closeToken = qScopeGuard([&] {
        CloseHandle(userToken);
    });

    if (!ImpersonateLoggedOnUser(userToken))
        return false;

    // Restore the service identity before the caller checks HKLM or starts the helper.
    const auto revertUser = qScopeGuard([] {
        if (!RevertToSelf())
            qFatal("Failed to restore service identity.");
    });

    const QString roamingPath = getRoamingAppDataPath(userToken);

    if (roamingPath.isEmpty())
        return false;

    const QString roamingRoot = QDir(roamingPath).canonicalPath();

    if (roamingRoot.isEmpty())
        return false;

    const QDir roaming(roamingRoot);
    const QDir vpnDir(roaming.filePath(
        QStringLiteral("Securepoint SSL VPN")));
    const QDir configDir(vpnDir.filePath(
        QStringLiteral("config")));

    const QString canonicalRoot = configDir.canonicalPath();
    const QString configRoot =
        canonicalRoot == configDir.absolutePath()
            ? canonicalRoot
            : QString();

    // Use a private, read-only SQLite connection and keep each profile ID paired with its path.
    const QString connectionName = QUuid::createUuid().toString();

    const auto removeConnection = qScopeGuard([&] {
        QSqlDatabase::removeDatabase(connectionName);
    });

    QSqlDatabase database = QSqlDatabase::addDatabase(
        QStringLiteral("QSQLITE"), connectionName);

    database.setConnectOptions(
        QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));

    database.setDatabaseName(
        vpnDir.filePath(QStringLiteral("sslvpn.sqlite")));

    if (!database.open())
        return false;

    QSqlQuery query(database);
    query.setForwardOnly(true);

    if (!query.exec(QStringLiteral(
            "SELECT [vpn-id], [vpn-config] "
            "FROM main.vpn ORDER BY [vpn-id]")))
        return false;

    QMap<qint32, QString> profileChecksums;

    while (query.next()) {
        bool valid = false;
        const qint64 profileId = query.value(0).toLongLong(&valid);

        if (!valid || profileId < 0 ||
            profileId > (std::numeric_limits<qint32>::max)())
            continue;

        const QString checksum = readConfigChecksum(
            configRoot,
            decodeProfilePath(query.value(1).toString())
        );

        profileChecksums.insert(
            static_cast<qint32>(profileId),
            checksum
        );
    }

    if (query.lastError().isValid())
        return false;

    checksums.swap(profileChecksums);

    return true;
}

// Check the selected user's stored approvals after the service identity has been restored.
// An absent or blank checksum counts as missing. Other read errors make the inventory
// incomplete, so do not publish a partial result. This check never writes an approval.
bool SslServerConnection::findProfilesMissingChecksums(const QString &userSid, const QList<qint32> &profileIds,
                                                       QList<qint32> &missingProfileIds)
{
    static const QRegularExpression sidPattern(QStringLiteral("\\AS-1-[0-9]+(?:-[0-9]+)+\\z"));
    if (!sidPattern.match(userSid).hasMatch())
        return false;

    QList<qint32> missing;
    for (const qint32 profileId : profileIds) {
        if (profileId < 0)
            return false;

        const QString key = QStringLiteral("SOFTWARE\\Securepoint\\SSLVPN\\Users\\%1\\Security\\%2")
                .arg(userSid).arg(profileId);
        wchar_t checksum[65] = {};
        DWORD size = sizeof(checksum);
        const LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, reinterpret_cast<LPCWSTR>(key.utf16()),
                                           L"Checksum", RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, checksum, &size);
        if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
            missing.append(profileId);
        } else if (status != ERROR_SUCCESS) {
            return false;
        } else if (QString::fromWCharArray(checksum).trimmed().isEmpty()) {
            missing.append(profileId);
        }
    }

    missingProfileIds = missing;
    return true;
}

// Only an explicit DWORD value of 1 enables the inventory path.
bool SslServerConnection::isChecksumInventoryPending()
{
    DWORD pending = 0;
    DWORD size = sizeof(pending);
    const LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Securepoint\\SSLVPN",
                                       L"ChecksumInventoryPending", RRF_RT_REG_DWORD, nullptr, &pending, &size);
    return status == ERROR_SUCCESS && size == sizeof(pending) && pending == 1;
}

// Return observed hashes for readable profiles that lack a stored checksum.
// These hashes describe the files on disk and are not approvals.
QMap<qint32, QString> SslServerConnection::collectMissingChecksums(
    const QString &inventorySid)
{
    QMap<qint32, QString> checksums;

    if (!readRoamingInventory(inventorySid, checksums))
        return {};

    QList<qint32> missingProfileIds;

    if (!findProfilesMissingChecksums(
            inventorySid, checksums.keys(), missingProfileIds))
        return {};

    QMap<qint32, QString> missingChecksums;

    for (const qint32 profileId : missingProfileIds) {
        const QString checksum = checksums.value(profileId);

        // A missing stored checksum is not a candidate if the file could not be read.
        if (!checksum.isEmpty())
            missingChecksums.insert(profileId, checksum);
    }

    return missingChecksums;
}

// This path passes observed hashes to a privileged writer. A missing value is not proof
// of approval, and the registry value can change between collection and the helper write.
void SslServerConnection::initMissingChecksums(const QString &inventorySid)
{
    constexpr int initTimeoutMs = 30000;
    QElapsedTimer timer;
    timer.start();

    const auto checksums = collectMissingChecksums(inventorySid);

    // An empty result can mean there is no work or that inventory failed. Leave the marker set.
    if (checksums.isEmpty()){return;}

    // Use the helper installed next to the service, not an executable found on PATH.
    const QDir applicationDir(QCoreApplication::applicationDirPath());
    const QString helperPath = applicationDir.filePath(QStringLiteral("Checksum.exe"));

    // Include inventory collection time in the shared wait budget.
    // Blocking file operations cannot be interrupted by this timer.
    for (auto entry = checksums.cbegin(); entry != checksums.cend(); ++entry) {
        const qint64 remainingMs = initTimeoutMs - timer.elapsed();
        if (remainingMs <= 0) {
            Debug::log(QStringLiteral("Checksum inventory: time limit reached."));
            return;
        }

        // The helper writes one profile per call.
        QProcess init;
        init.setWorkingDirectory(applicationDir.absolutePath());
        init.start(helperPath, 
            {
            QStringLiteral("-init-checksum-inventory"), inventorySid,
              QString::number(entry.key()), entry.value()});

        // Leave the marker set on failure. Earlier successful writes are not rolled back.
        if (!init.waitForFinished(static_cast<int>(remainingMs))
            || init.exitStatus() != QProcess::NormalExit || init.exitCode() != 0) {
            if (init.state() != QProcess::NotRunning)
                init.kill();
            Debug::log(QStringLiteral("Checksum inventory: failed for profile ID %1.").arg(entry.key()));
            return;
        }
        // Forward helper stdout to the service log; empty output is not a success message.
        Debug::log(QString::fromLatin1(init.readAllStandardOutput()).trimmed());
    }

    // All collected candidates for this SID succeeded, but other users and unreadable
    // profiles were not covered. The marker being removed is machine-wide.
    if (!clearChecksumInventoryPending()) 
    {
        Debug::log(QStringLiteral(
            "Failed to clear checksum inventory flag."));
    }
}

// Validates a proxy host (IPv4, IPv6 or host name) to prevent OpenVPN argument injection.
// On success the normalized value is written to *normalized.
static bool validHostOrIp(const QString &input, QString *normalized)
{
    // Reject empty input and leading/trailing whitespace.
    if (!normalized || input.isEmpty() || input != input.trimmed())
        return false;

    for (QChar c : input) {
        // Whitespace and control characters would split or break the command line.
        if (c.isSpace() || c.unicode() < 0x20 || c.unicode() == 0x7f)
            return false;
        // Reject bracketed IPv6 ("[::1]") and IPv6 zone IDs ("fe80::1%eth0").
        if (c == QLatin1Char('[') || c == QLatin1Char(']') || c == QLatin1Char('%'))
            return false;
    }

    // Accept a fully qualified name with trailing dot ("proxy.example.com.") by dropping the dot.
    QString host = input;
    if (host.endsWith(QLatin1Char('.')))
        host.chop(1);

    // First try to parse the input as an IP address.
    QHostAddress ip;
    if (ip.setAddress(host)) {
        // Only the canonical dotted quad a.b.c.d is accepted; short forms like "127.1" or "8080" are rejected.
        if (ip.protocol() == QAbstractSocket::IPv4Protocol && ip.toString() != host)
            return false;
        *normalized = ip.toString();
        return true;
    }

    // Otherwise treat it as a host name; convert IDN (e.g. umlauts) to ASCII punycode. Max. length is 253 (RFC 1035).
    const QByteArray ace = QUrl::toAce(host);
    if (ace.isEmpty() || ace.size() > 253)
        return false;

    // RFC 952/1123 host names: letters, digits and '-' only; '_' is intentionally rejected.
    static const QRegularExpression label(
        QStringLiteral("\\A[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\\z"));
    static const QRegularExpression numericOnly(QStringLiteral("\\A[0-9]+\\z"));

    // Each label must be 1-63 chars and must not start or end with '-' (blocks "--option" injection).
    const QList<QByteArray> parts = ace.split('.');
    for (const QByteArray &part : parts) {
        if (part.size() > 63 || !label.match(QString::fromLatin1(part)).hasMatch())
            return false;
    }

    // An all-numeric last label is no valid host name (e.g. "127.1" or "8080" not parsed as IPv4).
    if (numericOnly.match(QString::fromLatin1(parts.last())).hasMatch())
        return false;

    *normalized = QString::fromLatin1(ace);
    return true;
}

// Validates a proxy port: ASCII digits only, range 1-65535.
// On success the normalized value (e.g. "08080" -> "8080") is written to *normalized.
static bool validPort(const QString &input, QString *normalized)
{
    // Reject empty input and leading/trailing whitespace.
    if (!normalized || input.isEmpty() || input != input.trimmed())
        return false;

    // Only ASCII digits; rejects signs, spaces and non-ASCII digits.
    for (QChar c : input) {
        if (!c.isDigit() || c.unicode() > 0x7f)
            return false;
    }

    bool ok = false;
    const uint port = input.toUInt(&ok);
    if (!ok || port < 1 || port > 65535)
        return false;

    // Store the number itself, never the raw input.
    *normalized = QString::number(port);
    return true;
}

// We need in the next 10000 years no new one ;D
quint64 SslServerConnection::internalId = 0;

SslServerConnection::SslServerConnection(quint16 socketDescriptor, QObject *parent)
    : QThread (parent),
      blockSize (0),
      id (0)
{
    // Set the new internal id
    _threadId = internalId++;
    //
    Debug::log(QString("Create new connection with internal thread id %1 and socket descriptor %2")
               .arg(_threadId)
               .arg(socketDescriptor));

    // Init the ssl socket
    this->socket = new QSslSocket(this);
    this->socket->setProtocol(QSsl::AnyProtocol);
    this->socket->setSocketDescriptor(socketDescriptor);

    _srvCLI = new SrvCLI(socket);

    // Now bind some signal of the ssl socket
    QObject::connect(socket, SIGNAL(connected()), SLOT(slotAcceptedClient()));
    QObject::connect(socket, SIGNAL(disconnected()), SLOT(slotConnectionClosed()));
    QObject::connect(socket, SIGNAL(disconnected()), socket, SLOT(deleteLater()));
    QObject::connect(socket, SIGNAL(readyRead()), SLOT(slotStartRead()));
    QObject::connect(socket, SIGNAL(error(QAbstractSocket::SocketError)), SLOT(slotError(QAbstractSocket::SocketError)));
}

void SslServerConnection::run()
{
    //
    // When the thread is started, we only need to start the eventloop.
    // All other control is now via signal and slots
    //
    this->exec();
}

void SslServerConnection::setId(quint32 id)
{
    Debug::log(QString("Set connection id %1")
               .arg(id));
    //
    this->id = id;
}

quint32 SslServerConnection::getId()
{
    return this->id;
}

void SslServerConnection::setName(QString name)
{
    Debug::log(QString("Set connection name %1")
               .arg(name));
    //
    this->name = name;
}

QString SslServerConnection::getName()
{
    return this->name;
}

SslServerConnection::~SslServerConnection()
{
    Debug::log(QLatin1String("Delete ssl connection object"), DebugLevel::Destruktor);

    QListIterator<QPair<int, OpenVpn*> > i(vpnList);
    while (i.hasNext()) {
        QPair <int, OpenVpn*> item = i.next();
        item.second->disconnectVpn(true);
        item.second->deleteLater();
    }


    vpnList.clear();

    delete _srvCLI;
    _srvCLI = nullptr;
}

void SslServerConnection::slotAcceptedClient()
{
    // Provide feedback to the user about incoming connections. This
    // slot is only called if the connection was established, so all
    // communication is now encrypted.
    Debug::log(QLatin1String("Connection is now encrypted"));
}

void SslServerConnection::recDig(int id)
{
    Debug::log(QString("receive sig from %1").arg(id));
}

QString SslServerConnection::rewriteConfigPath(QString origin, QString newPathDirectory, ConfigPathTypes type)
{
    // Takes a configuration path and rewrite it to the new destination
    // Origin pathes looks like this:
    // ca filename
    // ca "filename"
    // ca 'filename'
    // ca "c:\\foo\\bar\\filename"
    // ca 'c:\\foo\\bar\\filename'

    // No destination dir, no new path...
    if (newPathDirectory.isEmpty()) {
        return "";
    }

    // We always need 2 parts, find the first space and take the right part of it
    int firstSpacePosition = origin.indexOf(" ");
    //
    if (firstSpacePosition == -1) {
        return "";
    }
    // Magic number alert ;)
    // -1 is to fix the position of the indexOf, due to it starts by 0
    // with the right method we need it by starting at 1,so we need to subtract one more char
    QString pathOrFilename (origin.right(origin.size() - firstSpacePosition - 1));
    // Cleanup string, remove all ",' and spaces
    pathOrFilename = pathOrFilename
                        .replace("'", "")
                        .replace("\"", "")
                        .simplified();

    // String should now looks like this
    // filename, c:\\foo\\bar\\filename
    // Check for a path
    if (pathOrFilename.indexOf("\\") > -1) {
        // Its a path, remove it, magic number explanation see above
        pathOrFilename = pathOrFilename.right(pathOrFilename.size() - pathOrFilename.lastIndexOf(("\\") - 1));
    }

    // We got only a filename, build the new
    QString setting;
    switch (type) {
        case ConfigPathTypes::CA:
            setting = "ca";
            break;
        case ConfigPathTypes::CERT:
            setting = "cert";
            break;
        case ConfigPathTypes::KEY:
            setting = "key";
            break;
        case ConfigPathTypes::AUTH:
            setting = "auth-user-pass";
            break;
        case ConfigPathTypes::EXTRA_CERTS:
            setting = "extra-certs";
            break;
        case ConfigPathTypes::SECRET:
            setting = "secret";
            break;
        case ConfigPathTypes::TLS_AUTH:
            setting = "tls-auth";
            break;
        case ConfigPathTypes::DH:
            setting = "dh";
            break;
        case ConfigPathTypes::PKCS12:
            setting = "pkcs12";
            break;
        case ConfigPathTypes::TLS_CRYPT:
            setting = "tls-crypt";
            break;
        default:
            return "";
    }

    return QString("%1 \"%2\\\\%3\"")
            .arg(setting)
            .arg(newPathDirectory.replace("/", "\\\\") /* OpenVPN needs escaped \ instead of / */)
            .arg(pathOrFilename);
}

void SslServerConnection::slotStartRead()
{
    //
    // Read the block until the complete block is avaiable
    //

    Debug::log (QLatin1String("Start reading"));

    QDataStream in(socket);
    in.setVersion(QDataStream::Qt_4_6);

    if (blockSize == 0) {
        if ((quint32) socket->bytesAvailable() < sizeof(qint64)) {
            return;
        }
        in >> blockSize;
    }

    if (socket->bytesAvailable() < blockSize) {
        return;
    }

     Debug::log (QLatin1String("Start reading"));
     this->blockSize = 0;


    QString command("");
    QString params("");

    in >> command;
    in >> params;


    //
    // Ab hier kann man munter drauf los mit den Daten ;)
    //

    // Den Befehl auswerten
    if (command.isEmpty()) {
        // Kein Befehl keine Aktion
        goto check_available;
    }

    //
    Debug::log(QLatin1String("Command: ") + command);
    //

    command = command.trimmed().toUpper();
    if (command == QLatin1String("OPEN")) {
        //
        // �ffnet eine Verbindung
        //

        // Hat die Parameterliste die richtige L�nge
        QStringList fields (params.split(";"));
        if (fields.size() == 8) {
            // 0: ID, 1: Username, 2: SID, 3: Path, 4: Content as Base64, 5: Interact, 6: Proxy-String, 7: isPortable
            // Ist der Eintrag schon in der Liste
            int configId (fields.at(0).toInt());
            QString configFullPath (fields.at(3));
            QString configPath = configFullPath.left(configFullPath.lastIndexOf("/"));
            QString originConfigPath (configPath);
            QString configName = configFullPath.right(configFullPath.size() - configFullPath.lastIndexOf("/") - 1);
            configName = configName.left(configName.size() - 5);
            QString usersVaultDirName;
            QString allVaultsPath;

            OpenVpn *item = this->foundItemInList(configId);
           // Q_ASSERT(item);

            if (!item) {
                Debug::log(QLatin1String("Open: No valid item. Build new one"));
            } else {
                // Objekt ist schon in der Liste, nicht gut = Fehler
                Debug::error(QLatin1String("Open: Object is already in list. Id: ") + fields.at(0));
                // Wenn es nicht connected oder connting status hat, l�schen und ein neues anlegen
                if (item->isConnectionStable() || item->isConnecting()) {
                    Debug::log(QLatin1String("Connecting or Connection is stable"));
                    // Nur den Status an den Client senden
                    item->sendStatus();
                    goto check_available;
                }

                // Item ist nicht verbunden oder verbindet sich gerade auch nicht
                // Deswegen wird das Objekt gekl�scht und ein neues angelegt
                this->removeItemFromList(item->id());
            }

            // Only "--http-proxy|--socks-proxy <host> <port>" is allowed; the string is rebuilt from validated values.
            // Never pass the raw client string on: it ends up in the openvpn.exe command line (run as SYSTEM).
            QString proxyString;
            {
                const QString proxyArgs = fields.at(6);
                // No proxy is fine, openvpn then connects directly
                if (!proxyArgs.isEmpty()) {
                    // Exactly 3 parts: option, host, port
                    const QStringList parts = proxyArgs.split(QLatin1Char(' '));
                    QString host;
                    QString port;
                    // Reject on wrong part count, unknown option, invalid host or invalid port
                    if (parts.size() != 3
                        || (parts.at(0) != QLatin1String("--http-proxy") && parts.at(0) != QLatin1String("--socks-proxy"))
                        || !validHostOrIp(parts.at(1), &host)
                        || !validPort(parts.at(2), &port)) {
                        _srvCLI->send(QString("%1;Invalid proxy settings, rejecting connect request!\n")
                                                .arg(configId), QLatin1String("ERROR"));
                        return;
                    }

                    // Use the normalized host and port, not the original input
                    proxyString = QStringList({parts.at(0), host, port}).join(QLatin1Char(' '));
                }
            }

            Debug::log(QLatin1String("Build new object"));

            if (!g_bPortable) {
                // Check if its exists an read the content
                QString username (fields.at(1));
                QString userSID (fields.at(2));                
                QString configContent (QByteArray::fromBase64(fields.at(4).toUtf8()));

                // Check if we got content
                if(configContent.isEmpty()) {
                    _srvCLI->send(QString("%1;Empty configuration file found %2\n")
                                            .arg(configId)
                                            .arg(configFullPath), QLatin1String("ERROR"));
                    //
                    return;
                }

                // Read the stored checksum before considering inventory.
                QSettings registry(QSettings::NativeFormat, QSettings::SystemScope, "Securepoint", "SSLVPN");
                QString registryHash = registry.value(QString("Users/%1/Security/%2/Checksum").arg(userSID).arg(configId)).toString();
                if(registryHash.simplified().isEmpty()) {
                    // The marker permits inventory for missing checksums, not mismatches.
                    if (isChecksumInventoryPending()) {
                        initMissingChecksums(userSID);
                        // The helper may have written this value; the comparison below does not distinguish its source.
                        registryHash = registry.value(QString("Users/%1/Security/%2/Checksum").arg(userSID).arg(configId)).toString();
                    }
                    else {
                        // Without the marker, reject a missing checksum without running inventory.
                        _srvCLI->send(QString("%1;No stored checksum found, rejecting connect request! %2\n")
                                                .arg(configId)
                                                .arg(configFullPath), QLatin1String("ERROR"));
                        return;
                    }
                } //else {
                    // We got a checksum, both must be equal!
                    const QString hashOfContent = configChecksum(configContent);
                    if (registryHash != hashOfContent) {
                        // Thats really bad stuff
                        _srvCLI->send(QString("%1;Checksum error, rejecting connect request! %2 Getting %3 expecting %4.\n")
                                                .arg(configId)
                                                .arg(configFullPath)
                                                .arg(hashOfContent)
                                                .arg(registryHash), QLatin1String("ERROR"));
                        //
                        return;
                    }

                    // Write a short notice
                    _srvCLI->send(QString("%1;Checksum %2 is okay\n")
                                            .arg(configId)
                                            .arg(hashOfContent), QLatin1String("LOG"));
                //}

                // Now read the config, rewrite the ca, cert, key,auth file paths and write it to a save space in %Programms%
                // This flag controls the connection reject if an invalid script security is detected

                // Additionally we check the config to some "special" settings which are unsafe fo rmany reasons.
                // Particularly we skip or reject settings which make it possible to do a local privilege escalation!
                // This happens already partly in 2.0.31(only rejecting custom scrips). This version rejects more settings.
                // If this feature are needed, please take the source of 2.0.30 and fork it.

                QStringList lines = configContent
                                    /* Replace possible crappy windows line ends with \n*/
                                    .replace("\r\n", "\n")
                                    /* And now split the lines into a list */
                                    .split("\n");

                int lineCount (lines.size());
                QStringList connectConfigLines;
                // Loop all lines and handle some of them (comments, ca, cert, key, auth-user-pass, script security etc.)
                // Please note that the client can't handle inline certs, keys and similar stuff.
                for (int lineIndex = 0; lineIndex < lineCount; ++lineIndex) {
                    QString line = lines.value(lineIndex);
                    // Cleanup spaces and other crap, replace all multi whitespaces with a single one
                    line = line.simplified();

                    // Check for comments
                    if (line.startsWith("#")) {
                        continue;
                    } else if (line.toLower().startsWith("win-sys")) {
                        // OpenVpn ignore this line. In case of rebuild-in this feature in future we skip it, due to security reasons.
                        continue;
                    } else if (line.toLower().startsWith("script-security")) {
                        // The user sets a new script security. Check the value
                        // Values possible:
                        // 0 - no execution allowd
                        // 1 - only build-in tools
                        // 2 - script file like vbs, bat ...
                        // 3 - password passed to scripts bei env variables
                        //
                        // Only 0 and 1 is allowed! All other connections are rejected!
                        // Split in key value
                        QStringList keyValue = line.split(" ");
                        // If its not 2 its not a valid value, reject it
                        bool isScriptSecurityError (false);
                        if (keyValue.size() != 2) {
                            isScriptSecurityError = true;
                        } else {
                            // Its a valid value check the value for level 0 and 1
                            QString value = keyValue.value(1);
                            //
                            if (!(value == "0" || value == "1")) {
                                isScriptSecurityError = true;
                            }
                        }

                        // Do we have an script security error?
                        if (isScriptSecurityError) {
                            // Yes, reject the connection! We'll never execute scripts with a script security higher than 1
                            // see: https://openvpn.net/community-resources/reference-manual-for-openvpn-2-4 @ �script-security level
                            _srvCLI->send(QString("%1;%2")
                                             .arg(configId)
                                             .arg("Unsafe configuration found: use of script-security greater than 1. This connection is rejected! For further informations see: https://openvpn.net/community-resources/reference-manual-for-openvpn-2-4, section: script-security level"), QLatin1String("ERROR"));
                            return;
                        }
                    }

                    // All checks are done, append line to the connection config.
                    connectConfigLines.append(line);
                }

                // Rewrite config data
                configContent = connectConfigLines.join("\n");

                // Get this app dir
                QString serviceDir (qApp->applicationDirPath());
                QString allUsersVault (serviceDir + "/vault");
                QString usersVault (serviceDir + "/vault/" + userSID);
                QString vaultConfigName = QUuid::createUuid().toString()
                                                             .replace("{", "")
                                                             .replace("}", "");

                // Remove dir
                QDir allUsersVaultDir(allUsersVault);
                if (allUsersVaultDir.exists(allUsersVault)) {
                    allUsersVaultDir.removeRecursively();
                }

                // Create a new clean one
                QDir usersVaultDir (usersVault);
                if (!usersVaultDir.mkpath(usersVault)) {
                    _srvCLI->send(QString("%1;Can't create configuration vault.\n")
                                            .arg(configId), QLatin1String("ERROR"));
                    //
                    return;
                }

                {
                    // All fine, write file
                    QFile writer (usersVault + "/" + vaultConfigName + ".ovpn");
                    if (!writer.open(QFile::WriteOnly | QFile::Truncate)) {
                        _srvCLI->send(QString("%1;Can't write configuration file.\n")
                                                .arg(configId), QLatin1String("ERROR"));
                        //
                        return;
                    }

                    writer.write(configContent.toUtf8());
                    writer.flush();
                    writer.waitForBytesWritten(500);

                    writer.close();
                }

                // After this pass the new file to openvpn
                configPath = usersVault;
                configName = vaultConfigName;

                //
                usersVaultDirName = userSID;
                allVaultsPath = allUsersVault;

            } // End of portable check

            // Resume with normal connect
            // Alls ok, wir bauen us ein neues Objekt
            OpenVpn *sslVpn = new OpenVpn (_srvCLI);
            // Nun die Parameter setzen            
            sslVpn->setConfigPath(configPath);
            sslVpn->setConfigName(configName);
            sslVpn->setUseInteract(fields.at(5));
            sslVpn->setProxyString(proxyString);
            sslVpn->setId(configId);
            sslVpn->setUserVaultDirName(usersVaultDirName);
            sslVpn->setVaultDirName(allVaultsPath);
            sslVpn->setOriginConfigPath(originConfigPath);

            QObject::connect(sslVpn, SIGNAL(foobar(int)), this, SLOT(recDig(int)));

            // Noch ein paar Signale binden
            //
            // Das Objekt hat sich zum l�schen markiert
            QObject::connect(sslVpn, SIGNAL(removeItemFromList(int)), this, SLOT(removeItemFromList(int)));
            //
            // Nachrichten aus dem Objekt senden
            QObject::connect(sslVpn, SIGNAL(sendMessage(QString,QString)), _srvCLI, SLOT(send(QString,QString)));

            Debug::log(QLatin1String("Add item to list"));
            // Nun das Objekt an die Liste anf�gen
            vpnList.append(qMakePair(configId, sslVpn));
            //
            // Nun das OpenVpn verbinden
            Debug::log(QLatin1String("Start connection"));

            _srvCLI->send(QString("%2;Try to start OpenVPN connection %1 %3\n").arg(configName).arg(configId).arg(configPath), QLatin1String("LOG"));
            // Ohne Verz�gerung den connect aufrufen
            sslVpn->connectToVpn();
            //
        }
    } else if (command == QLatin1String("CLOSE")) {
        //
        // Aktive Verbindung schliessen und die OpenVpn Instanz beenden
        //
        if (params.isEmpty()) {
            Debug::error(QLatin1String("Close: No params."));
            goto check_available;
        }

        OpenVpn *item = 0;
        // We need to check if we need to use another connection
        // because we got a cli command from a client
        if (params.indexOf(";") > 0) {
            Debug::error(QLatin1String("Close: CLI command"));
            // Get the client id and the conneciton id
            QStringList ids = params.split(";");
            //
            if (ids.size() != 2) {
                Debug::error(QLatin1String("Close: invalid client;connectionid."));
                goto check_available;
            }

            int clientId = QString(ids.value(0)).toInt();
            int connectionId = QString(ids.value(1)).toInt();

            auto list = Service::instance()->GetServer()->connectionsList();
            //
            for(auto i = 0; i < list->count(); ++i) {
                if(list->element(i) != this) {
                    if (list->element(i)->getId() == clientId) {
                        Debug::error(QLatin1String("Close: Find connection"));
                        item = list->element(i)->foundItemInList(connectionId);
                        break;
                    }
                }
            }

            // Check
            if (!item) {
                Debug::error(QLatin1String("Close: No valid item."));
                goto check_available;
            }

        } else {
            Debug::error(QLatin1String("Close: Nornmal client command"));
            // Normal client, no cli command
            // Get the connection
            item = this->foundItemInList(params.toInt());

            Q_ASSERT(item);

            if (!item) {
                Debug::error(QLatin1String("Close: No valid item."));
                goto check_available;
            }
        }

        // Disconnect triggern
        if (item) {
            item->disconnectVpn();
        }
    } else if (command == QLatin1String("STATUS")) {

        if (params.isEmpty()) {
             goto check_available;
        }

        OpenVpn *item = this->foundItemInList(params.toInt());
        Q_ASSERT(item);

        if (!item) {
            Debug::log(QLatin1String("Send status"));
            _srvCLI->send(QString("%1;%2;%3;%4;%5")
                .arg(params.toInt())
                .arg(QLatin1String("0"))
                .arg(QLatin1String("0"))
                .arg(-1)
                .arg(""), QLatin1String("STATUS"));
             goto check_available;
        }

        // Den Status des Objektes senden
        item->sendStatus();

    } else if (command == QLatin1String("UNEEDED")) {

        if (params.isEmpty()) {
            goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
            OpenVpn *item = this->foundItemInList(params.left(index).toInt());

            if (!item) {
                Debug::error(QLatin1String("USER NEEDED: No valid item."));
                goto check_available;
            }
            item->setUsername(params.right(params.length() - index - 1));
        }
    } else if (command == QLatin1String("PKNEEDED")) {
        if (params.isEmpty()) {
             goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
            OpenVpn *item = this->foundItemInList(params.left(index).toInt());

            if (!item) {
                Debug::error(QLatin1String("Private NEEDED: No valid item."));
                goto check_available;
            }
            item->setPrivateKey(params.right(params.length() - index - 1));
        }
    } else if (command == QLatin1String("PWDNEEDED")) {
        if (params.isEmpty()) {
             goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
             OpenVpn *item = this->foundItemInList(params.left(index).toInt());

             if (!item) {
                 Debug::error(QLatin1String("PASS NEEDED: No valid item."));
                 goto check_available;
             }
             item->setPassword(params.right(params.length() - index - 1));
        }
    } else if (command == QLatin1String("CKNEEDED")) {
        if (params.isEmpty()) {
             goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
            OpenVpn *item = this->foundItemInList(params.left(index).toInt());

            if (!item) {
                Debug::error(QLatin1String("OTP NEEDED: No valid item."));
                goto check_available;
            }
            item->setChallengeKey(params.right(params.length() - index - 1));
        }
    } else if (command == QLatin1String("HTTPUSERNEEDED")) {
        if (params.isEmpty()) {
             goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
            OpenVpn *item = this->foundItemInList(params.left(index).toInt());

            if (!item) {
                Debug::error(QLatin1String("HTTP NEEDED: No valid item."));
                goto check_available;
            }
            item->setUsername(params.right(params.length() - index - 1));
        }

    } else if (command == QLatin1String("HTTPPASSNEEDED")) {
        if (params.isEmpty()) {
             goto check_available;
        }

        auto index = params.indexOf(";");

        if(index != -1)
        {
            OpenVpn *item = this->foundItemInList(params.left(index).toInt());

            if (!item) {
                Debug::error(QLatin1String("HTTP Pass NEEDED: No valid item."));
                goto check_available;
            }
            item->setPassword(params.right(params.length() - index - 1));
        }

    } else if (command == QLatin1String("ADDTAP")) {
        //
        // Installiert ein neues Tap Device
        Debug::log(QLatin1String("Add a tap device is triggered."));
        //
        TapDriver tapDriver;
        if (!tapDriver.installTapDriver()) {
            // Tap Device konnte nicht installiert werden
            Debug::error(QLatin1String("Can't install tap device"));
           _srvCLI->send(QLatin1String("ERROR"), QLatin1String("TAPINSTALL"));
             goto check_available;
        }
        Debug::log(QLatin1String("Tap device installed successfully"));
        _srvCLI->send(QLatin1String("OK"), QLatin1String("TAPINSTALL"));
    } else if(command == QLatin1String("TAPCOUNT")) {
         TapDriver tapDriver;
         _srvCLI->send(QString("%1").arg(tapDriver.deviceCount()), QLatin1String("TAPCOUNT"));
         Debug::log(QLatin1String("_srvCLI->send tapcount"));
    } else if (command == QLatin1String("REMOVETAP")) {
        //
        // Installiert ein neues Tap Device
        Debug::log(QLatin1String("Remove all tap devices is triggered."));
        //
        TapDriver tapDriver;
        if (!tapDriver.removeTapDriver()) {
            // Die Tap Devices konnten nicht entfernt werden
            Debug::error(QLatin1String("Can't remove tap devices"));
            _srvCLI->send(QLatin1String("ERROR"), QLatin1String("TAPREMOVE"));
            goto check_available;
        }
        Debug::log(QLatin1String("Tap devices removes successfully"));
        _srvCLI->send(QLatin1String("OK"), QLatin1String("TAPREMOVE"));
    } else if (command == QLatin1String("DUMMY")) {
        this->setName(params);
        //
        // Test, f�r ist der service vorhanden
        Debug::log(QLatin1String("Test command is triggered."));
        _srvCLI->send(QString("Ok;%1").arg(getId()), QLatin1String("DUMMY"));
        //_srvCLI->send(QLatin1String("OK"), QLatin1String("DUMMY"));
    } else if (command == QLatin1String("GET_CLIENTS")) {
        auto list = Service::instance()->GetServer()->connectionsList();
        QString clients;
        for(auto i = 0; i < list->count(); ++i)
        {
            if(list->element(i) != this)
            {
                QString entry = list->element(i)->getName();
                entry += QString(" %1").arg(list->element(i)->getId());
                entry += QLatin1String("\n");
                clients.append(entry);
            }
        }


        _srvCLI->send(clients, QLatin1String("GET_CLIENTS"));
     } else if(command == QLatin1String("GETLOG")) {

         auto index = params.indexOf(";");

         if(index != -1)
         {
             auto con = Service::instance()->GetServer()->connectionsList()->element(params.left(index).toInt());
             if(con)
             {
                 auto conIndex = params.right(params.length() - index - 1).toInt();
                 if(con->srvcli())
                     con->srvcli()->send(QString("%1;%2").arg(getId()).arg(conIndex), "GETLOG");
                 else
                     _srvCLI->send("GETLOG", "ERROR");
             }
             else
                 _srvCLI->send("GETLOG", "ERROR");
         }
    } else if(command == QLatin1String("GETLOG_RESP")) {

        auto index = params.indexOf(";");

         if(index != -1)
         {
             auto con = Service::instance()->GetServer()->connectionsList()->element(params.left(index).toInt());
             if(con)
             {
                 if(con->srvcli())
                     con->srvcli()->send(QString(params.right(params.length() - index - 1)), "VPN_LOG");
                 else
                     _srvCLI->send("GETLOG", "ERROR");
             }
             else
                 _srvCLI->send("GETLOG", "ERROR");
         }
        return;
    } else if(command == QLatin1String("GET_ERROR")) {

         auto index = params.indexOf(";");

         if(index != -1)
         {
             auto con = Service::instance()->GetServer()->connectionsList()->element(params.left(index).toInt());
             if(con)
             {
                 auto conIndex = params.right(params.length() - index - 1).toInt();
                 con->srvcli()->send(QString("%1;%2").arg(getId()).arg(conIndex), "GET_ERROR");
             }
             else
                 _srvCLI->send("GET_ERROR", "ERROR");
         }
    } else if(command == QLatin1String("GET_ERROR_RESP")) {

        auto index = params.indexOf(";");

         if(index != -1)
         {
             auto con = Service::instance()->GetServer()->connectionsList()->element(params.left(index).toInt());
             if(con)
             {
                 con->srvcli()->send(QString(params.right(params.length() - index - 1)), "VPN_ERROR");
             }
             else
                 _srvCLI->send("GET_ERROR", "ERROR");
         }
        return;
    } else if(command == QLatin1String("STOP_CLIENTS")) {
        auto list = Service::instance()->GetServer()->connectionsList();
        QString clients;
        for(auto i = 0; i < list->count(); ++i)
        {
            list->element(i)->srvcli()->send("", "STOP_CLIENT");
        }

        _srvCLI->send("STOP", "STUFF");
        return;
    } else if(command == QLatin1String("ALL_STATUS")) {
        auto list = Service::instance()->GetServer()->connectionsList();
        QString clients;
        for(auto i = 0; i < list->count(); ++i)
        {
            //list->element(i)->
        }

         _srvCLI->send("DATA", "ALL_STATUS");
        return;
    } else if (command == QLatin1String("WRITE_CHECKSUM")) {
        //
        // Checksum writing moved to Checksum.exe.
        // The service must no longer write checksums.
        //
    } else if (command == QLatin1String("CHECKSUM")) {
        //
        // Create a checksum of the configuration and store it into the registry
        // Checksum creation/writing moved to Checksum.exe.
        // The service must no longer write checksums.
        //
    } else if (command == QLatin1String("REMOVE_CHECKSUM")) {
        //
        // Removing checksums requires admin rights, so it is done by Checksum.exe (-remove).
        // The service only verifies the client signature, not the admin rights of its user, so it ignores this command.
        //
    } else {
        // unknown command error
        Debug::error(QLatin1String("Unknown command: ") + command + QLatin1String(" - P: ") + params);
    }

check_available:

    if(socket->bytesAvailable())
    {
        QCoreApplication::processEvents();
        emit slotStartRead();
    }
}

OpenVpn *SslServerConnection::foundItemInList(const int &id)
{
    //
    // Search an id on the openvpn list
    // and return on success a pointer to the object
    //
    OpenVpn *ret (0);

    Debug::log(QString("Find item -> list size %1").arg(vpnList.size()));

    // Liste durchlaufen
    QListIterator<QPair<int, OpenVpn*> > i(vpnList);
    while (i.hasNext()) {
        // Wenn die Id stimmt, das Objekt zur�ckgeben
        QPair <int, OpenVpn*> item = i.next();
        //
        Debug::log(QString ("List item -> Id: %1").arg(item.first));
        if (item.first == id) {
            // Item gefunden, das OpenVpn-Objekt zur�ckgeben
            ret = item.second;
            // Raus hier
            break;
        }
    }

    Debug::log(QString("Find item end -> list size %1").arg(vpnList.size()));

    return ret;
}

void SslServerConnection::removeItemFromList(int id)
{
    //
    // Search an OpenVPN object with the given id
    // delete and remove it from the list
    //
    Debug::log(QString("Remove item  %2 -> list size %1").arg(vpnList.size()).arg(id));
    // Liste durchlaufen
    QMutableListIterator<QPair<int, OpenVpn*> > i(vpnList);
    while (i.hasNext()) {
        // Wenn die Id stimmt, das Objekt zur�ckgeben
        QPair <int, OpenVpn*> item = i.next();
        //
        Debug::log(QString ("Rm list item -> Id: %1 - %2").arg(item.first).arg(id));
        if (item.first == id) {
            Debug::log(QString ("Delete list item -> Id: %1").arg(item.first));
            OpenVpn *ssl = item.second;
            // Alle Signale diconnecten
            QObject::disconnect(ssl, 0, 0, 0);
            // Aus der Liste entfernen
            i.remove();
            // L�schen
            QTimer::singleShot(250, ssl, SLOT(deleteLater()));
            // Raus hier
            break;
        }
    }
    Debug::log(QString("Remove item end -> list size %1").arg(vpnList.size()));
}

void SslServerConnection::slotConnectionClosed()
{
    //
    // Connection is closed emit signal after we wait a short time
    //
    emit connectionIsClosed();
}

void SslServerConnection::slotError(QAbstractSocket::SocketError err)
{
    //
    // Error while conntecting
    //

    Q_UNUSED(err)

    if (socket->state() != QAbstractSocket::ConnectedState) {
        slotConnectionClosed();
    }
}

const quint64 SslServerConnection::threadId() const
{
    //
    // Return the internal id of this thread
    //
    return _threadId;
}
