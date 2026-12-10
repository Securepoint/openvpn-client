#include "checksum.h"

#include <userinfo.h>
#include <servicelog.h>
#include <srvcli.h>
#include <servicelogdata.h>
#include <cstring>
#include <debug/debug.h>

extern bool g_bPortable;

Checksum* Checksum::thisInstance = nullptr;

Checksum* Checksum::instance() {
    if (!thisInstance) {
        thisInstance = new Checksum();
    }

    return thisInstance;
}

Checksum::Checksum()
{

}

void Checksum::createNewChecksum(const QString &content, qint32 configId, const QString &configPath)
{
    if (g_bPortable) {
        return;
    }

    QString configContent (QByteArray::fromBase64(content.toUtf8()));
    QString hashOfContent(QCryptographicHash::hash(configContent.toUtf8(), QCryptographicHash::Sha256).toHex());


    std::wstring params = QString(QString("-id %1 -user %2 -sid %3 -path %4 -sum %5%6")
                                  .arg(configId)
                                  .arg(UserInfo::instance()->currentLogonUser())
                                  .arg(UserInfo::instance()->currentLogonSID())
                                  .arg(configPath)
                                  .arg(hashOfContent)
                                  .arg((g_bPortable ? " -portable" : ""))
                                  ).toStdWString();
    std::wstring dir = qApp->applicationDirPath().toStdWString();

    SHELLEXECUTEINFOW ShExecInfo = { 0 };
    ShExecInfo.cbSize = sizeof(ShExecInfo);
    ShExecInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    ShExecInfo.lpFile = L"checksum.exe";
    ShExecInfo.lpParameters = params.c_str();
    ShExecInfo.lpDirectory = dir.c_str();
    ShExecInfo.nShow = SW_SHOW;

    if (!ShellExecuteExW(&ShExecInfo)){
        // Crap
        ServiceLogData::instance()->append(configId, QString("Admin check failed, skipping write of checksum\n"));
        //
        return;
    }

    WaitForSingleObject(ShExecInfo.hProcess, INFINITE);
    CloseHandle(ShExecInfo.hProcess);
}

void Checksum::createNewChecksumFromFile(qint32 configId, const QString &configPath)
{
    this->createNewChecksum(this->base64OfFileContent(configId, configPath), configId, configPath);
}

bool Checksum::removeChecksum(qint32 configId)
{
    if (g_bPortable) {
        // Portable mode does not store a machine-wide checksum, so there is nothing to revoke.
        return true;
    }

    // Removal needs admin rights: checksum.exe requires elevation (UAC)
    // Only SID and ID are needed; a user name must not become helper options.
    std::wstring params = QString("-remove -id %1 -sid %2")
                                  .arg(configId)
                                  .arg(UserInfo::instance()->currentLogonSID())
                                  .toStdWString();
    // Must stay alive until ShellExecuteExW returns (lpDirectory only stores a pointer)
    std::wstring dir = qApp->applicationDirPath().toStdWString();
    std::wstring helperPath = (qApp->applicationDirPath() + "/checksum.exe").toStdWString();

    SHELLEXECUTEINFOW ShExecInfo = { 0 };
    ShExecInfo.cbSize = sizeof(ShExecInfo);
    // We need the process handle to wait for the end of checksum.exe
    ShExecInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    ShExecInfo.lpFile = helperPath.c_str();
    ShExecInfo.lpParameters = params.c_str();
    ShExecInfo.lpDirectory = dir.c_str();
    ShExecInfo.nShow = SW_SHOW;

    // A successful launch does not confirm deletion; UAC cancellation also fails here.
    if (!ShellExecuteExW(&ShExecInfo)) {
        const DWORD error = GetLastError();
        ServiceLogData::instance()->append(configId, QString("Failed to start checksum removal (Windows error %1).\n").arg(error));
        return false;
    }

    // Without a process handle, the helper's result cannot be verified.
    if (!ShExecInfo.hProcess) {
        ServiceLogData::instance()->append(configId, QString("Checksum removal returned no process handle.\n"));
        return false;
    }

    // A timeout leaves the helper running; its final result is then unknown.
    const DWORD waitResult = WaitForSingleObject(ShExecInfo.hProcess, 30000);
    DWORD exitCode = 1;
    const bool exitCodeAvailable = waitResult == WAIT_OBJECT_0
                                  && GetExitCodeProcess(ShExecInfo.hProcess, &exitCode);
    CloseHandle(ShExecInfo.hProcess);

    // Exit code 0 is the helper's success contract; termination alone is insufficient.
    if (!exitCodeAvailable || exitCode != 0) {
        ServiceLogData::instance()->append(configId, QString("Checksum removal failed (wait result %1, exit code available %2, exit code %3).\n")
                                          .arg(waitResult).arg(exitCodeAvailable).arg(exitCode));
        return false;
    }

    return true;
}

QString Checksum::base64OfContent(const QStringList &content)
{
    return this->normalizeContent(content.join("")).toBase64();
}

QString Checksum::base64OfContent(const QString &content)
{
    return this->normalizeContent(content).toBase64();
}

QByteArray Checksum::normalizeContent(QString content)
{
    QStringList lines = content.replace("\r\n", "\n").split("\n");
    //
    int linesCount = lines.size();
    QString normalizedContent;
    //
    for (int lineIndex = 0; lineIndex < linesCount; ++lineIndex) {
        QString line = lines.value(lineIndex);
        normalizedContent.append(line.trimmed() + "\n");
    }

    return normalizedContent.toUtf8();
}

QByteArray Checksum::base64OfFileContent(qint32 configId, const QString &path)
{
    QFile config(path);

    //
    if (!config.open(QIODevice::ReadOnly)) {
        // Crap
        ServiceLogData::instance()->append(configId, QString("Process configuration file not found\n"));
        //
        return nullptr;
    }

    // File is open read lines
    QTextStream in(&config);

    //
    QString content;
    //
    while (!in.atEnd()) {
        // Read line
        content += in.readLine() + (in.atEnd() ? "" : "\n");
    }

    //
    config.close();

    QByteArray data = this->normalizeContent(content);

    return data.toBase64();
}

