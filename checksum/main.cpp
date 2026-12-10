#include <cstdio>
#include <cstring>
#include <QString>
#include <QSettings>


int main(int argc, char *argv[])
{
            QSettings registry(QSettings::NativeFormat, QSettings::SystemScope, "Securepoint", "SSLVPN");

        // Installer mode only marks the inventory as pending; it does not approve any profiles.
        if (argc == 2 && !strcmp(argv[1], "-mark-checksum-inventory")) {

            registry.setValue(QStringLiteral("ChecksumInventoryPending"), 1);
            registry.sync();
            return registry.status() == QSettings::NoError ? 0 : 2;
        }

        if (argc > 1 && !strcmp(argv[1], "-init-checksum-inventory")) {
            if (argc != 5) {
                return 1;
            }

        const QString userSid = QString::fromLatin1(argv[2]);

        bool validId = false;
        const int id = QString::fromLatin1(argv[3]).toInt(&validId);

        const QString sum = QString::fromLatin1(argv[4]);

        if (userSid.isEmpty() || !validId || id < 0 || sum.isEmpty()) {
            return 1;
        }

        // This writes the observed hash to the same value as manual approval.
        // This mode does not verify the marker, provenance, or that the value is still missing.
        registry.setValue(
            QString("Users/%1/Security/%2/Checksum")
                .arg(userSid)
                .arg(id),
            sum
        );

        registry.sync();

        return registry.status() == QSettings::NoError ? 0 : 2;
    }
    
    // Command line arguments
    QString user;
    QString userSid;
    QString path;
    QString portable("0");
    QString sum;
    int id(-1);
    bool remove(false);

    // Parse command line arguments
    for (int x = 1; x < argc; x++) {
        if (!strcmp(argv[x], "-user") && x + 1 < argc) {
            user = QString(argv[x + 1]);
            x++;
        } else if (!strcmp(argv[x], "-sid") && x + 1 < argc) {
            userSid = QString(argv[x + 1]);
            x++;
        } else if (!strcmp(argv[x], "-path") && x + 1 < argc) {
            path = QString(argv[x + 1]);
            x++;
        } else if (!strcmp(argv[x], "-sum") && x + 1 < argc) {
            sum = QString(argv[x + 1]);
            x++;
        } else if (!strcmp(argv[x], "-remove")) {
            remove = true;
        } else if (!strcmp(argv[x], "-portable")) {
            portable = "1";
        } else if (!strcmp(argv[x], "-id") && x + 1 < argc) {
            id = QString(argv[x + 1]).toInt();
            x++;
        }
    }

    // Remove mode needs only the entry to delete (SID + id), add mode needs all values
    if (remove) {
        if (userSid.isEmpty() || id == -1) {
            return 1;
        }
    } else if (user.isEmpty() || userSid.isEmpty() || path.isEmpty() || sum.isEmpty() || id == -1) {
        return 1;
    }

    // No checksum needs to be stored in portable mode
    if (portable == "1") {
        return 0;
    }

    if (remove) {
        // Delete the whole entry of this connection (checksum and everything below it)
        registry.remove(QString("Users/%1/Security/%2").arg(userSid).arg(id));
        registry.sync();

        // Drop the user key if no checksums are left
        registry.beginGroup(QString("Users/%1").arg(userSid));
        bool empty = registry.allKeys().isEmpty();
        registry.endGroup();
        if (empty) {
            registry.remove(QString("Users/%1").arg(userSid));
        }

        registry.sync();

        // 2 = registry access failed (e.g. missing rights)
        return registry.status() == QSettings::NoError ? 0 : 2;
    }

    // Store the checksum directly in the registry
    registry.setValue(
        QString("Users/%1/Security/%2/Checksum")
            .arg(userSid)
            .arg(id),
        sum
    );

    registry.sync();

    return registry.status() == QSettings::NoError ? 0 : 2;
}