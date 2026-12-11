#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

class AuthManager
{
public:
    // Generate self-signed SSL/TLS certificates for FreeRDP if they don't already exist
    static void generateCertificate();

    // Authenticate user credentials via PAM (or bypass if RDP_NO_AUTH / RDP_PASSWORD set)
    static bool authenticateUser(const QString& username, const QString& password);

    // Check if authentication bypass is enabled via RDP_NO_AUTH
    static bool isNoAuthEnabled();

    // Prepare temporary NTLM SAM database file for Windows mstsc NLA authentication
    static QString setupSamDatabase();

    // Remove temporary SAM database file
    static void cleanupSamDatabase(QString& samFilePath);

    // Allowed local/configured usernames for SAM & RDP_PASSWORD validation
    static QStringList allowedUsernames();

    // Strip DOMAIN\ prefix or @domain suffix and default to local session user if empty
    static QString normalizeUsername(const QString& rawUsername);

    // Decode FreeRDP SEC_WINNT_AUTH_IDENTITY credential buffers safely
    static QString decodeCredential(const char* data, int length, bool unicode);

    // Constant-time byte comparison for secrets
    static bool constantTimeEquals(const QByteArray& a, const QByteArray& b);
};
