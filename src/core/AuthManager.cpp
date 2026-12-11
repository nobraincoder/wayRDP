#include "core/AuthManager.h"
#include <QDebug>
#include <QProcess>
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QTextStream>
#include <openssl/crypto.h>
#include <openssl/provider.h>
#include <security/pam_appl.h>
#include <winpr/ntlm.h>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

static void ensureOpenSslProviders()
{
    static std::once_flag once;
    std::call_once(once, []() {
        if (!OSSL_PROVIDER_load(nullptr, "legacy")) {
            qWarning() << "AuthManager: Failed to load OpenSSL legacy provider (MD4/NTLM may be unavailable)";
        }
        if (!OSSL_PROVIDER_load(nullptr, "default")) {
            qWarning() << "AuthManager: Failed to load OpenSSL default provider";
        }
    });
}

struct PamUserData {
    QByteArray username;
    QByteArray password;
    ~PamUserData() {
        if (!password.isEmpty()) {
            OPENSSL_cleanse(password.data(), static_cast<size_t>(password.size()));
        }
        if (!username.isEmpty()) {
            OPENSSL_cleanse(username.data(), static_cast<size_t>(username.size()));
        }
    }
};

static int pamConversation(int num_msg, const struct pam_message** msg,
                           struct pam_response** resp, void* appdata_ptr)
{
    if (num_msg <= 0 || !resp || !appdata_ptr) {
        return PAM_CONV_ERR;
    }
    struct pam_response* reply = static_cast<pam_response*>(calloc(num_msg, sizeof(struct pam_response)));
    if (!reply) return PAM_BUF_ERR;

    PamUserData* ud = static_cast<PamUserData*>(appdata_ptr);
    for (int i = 0; i < num_msg; ++i) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF) {
            reply[i].resp = strdup(ud->password.constData());
            reply[i].resp_retcode = 0;
        } else if (msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            reply[i].resp = strdup(ud->username.constData());
            reply[i].resp_retcode = 0;
        } else {
            reply[i].resp = nullptr;
            reply[i].resp_retcode = 0;
        }
    }
    *resp = reply;
    return PAM_SUCCESS;
}

bool AuthManager::constantTimeEquals(const QByteArray& a, const QByteArray& b)
{
    if (a.size() != b.size()) {
        return false;
    }
    if (a.isEmpty()) {
        return true;
    }
    return CRYPTO_memcmp(a.constData(), b.constData(), static_cast<size_t>(a.size())) == 0;
}

QString AuthManager::decodeCredential(const char* data, int length, bool unicode)
{
    if (!data || length <= 0) {
        return QString();
    }

    QString decoded;
    if (unicode) {
        const int count = length / static_cast<int>(sizeof(char16_t));
        if (count <= 0) {
            return QString();
        }
        QByteArray aligned(count * static_cast<int>(sizeof(char16_t)), Qt::Uninitialized);
        memcpy(aligned.data(), data, static_cast<size_t>(count) * sizeof(char16_t));
        decoded = QString::fromUtf16(reinterpret_cast<const char16_t*>(aligned.constData()), count);
        OPENSSL_cleanse(aligned.data(), static_cast<size_t>(aligned.size()));
    } else {
        decoded = QString::fromLatin1(data, length);
    }

    while (decoded.endsWith(QChar('\0'))) {
        decoded.chop(1);
    }
    return decoded;
}

QStringList AuthManager::allowedUsernames()
{
    QStringList users;
    QString localUser = qEnvironmentVariable("USER");
    if (localUser.isEmpty()) localUser = qEnvironmentVariable("LOGNAME");
    if (localUser.isEmpty()) {
        char* l = getlogin();
        if (l) localUser = QString::fromUtf8(l);
    }
    if (!localUser.isEmpty()) {
        users << localUser;
        if (localUser != localUser.toLower()) {
            users << localUser.toLower();
        }
    }
    QString customUser = qEnvironmentVariable("RDP_USERNAME");
    if (!customUser.isEmpty() && !users.contains(customUser)) {
        users << customUser;
        if (customUser != customUser.toLower()) {
            users << customUser.toLower();
        }
    }
    return users;
}

QString AuthManager::normalizeUsername(const QString& rawUsername)
{
    QString username = rawUsername;
    if (username.contains('\\')) {
        username = username.section('\\', -1);
    }
    if (username.contains('@')) {
        username = username.section('@', 0, 0);
    }
    if (username.isEmpty()) {
        username = qEnvironmentVariable("USER");
        if (username.isEmpty()) username = qEnvironmentVariable("LOGNAME");
        if (username.isEmpty()) {
            char* login = getlogin();
            if (login) username = QString::fromUtf8(login);
        }
    }
    return username;
}

void AuthManager::generateCertificate()
{
    QString certDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(certDir);
    ::chmod(certDir.toUtf8().constData(), 0700);
    QString certPath = certDir + "/server.crt";
    QString keyPath = certDir + "/server.key";

    if (QFile::exists(certPath) && QFile::exists(keyPath)) {
        QFile::setPermissions(keyPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        return;
    }

    qInfo() << "Generating self-signed SSL/TLS certificate for FreeRDP...";
    mode_t oldUmask = ::umask(0077);
    QProcess proc;
    proc.start("openssl", QStringList() << "req" << "-x509" << "-newkey" << "rsa:2048"
                                         << "-keyout" << keyPath << "-out" << certPath
                                         << "-days" << "3650" << "-nodes"
                                         << "-subj" << "/CN=wayrdp"
                                         << "-addext" << "extendedKeyUsage=serverAuth,1.3.6.1.4.1.311.54.1.2"
                                         << "-addext" << "basicConstraints=critical,CA:TRUE"
                                         << "-addext" << "subjectAltName=DNS:localhost,IP:127.0.0.1");
    proc.waitForFinished();
    ::umask(oldUmask);

    if (proc.exitCode() == 0) {
        QFile::setPermissions(keyPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        qInfo() << "Successfully generated SSL certificates at" << certPath;
    } else {
        qWarning() << "Failed to generate certificates via OpenSSL:" << proc.readAllStandardError();
    }
}

bool AuthManager::isNoAuthEnabled()
{
    const QString env = qEnvironmentVariable("RDP_NO_AUTH").trimmed().toLower();
    return (env == "1" || env == "true" || env == "yes");
}

bool AuthManager::authenticateUser(const QString& username, const QString& password)
{
    if (isNoAuthEnabled()) {
        qInfo() << "Authentication bypassed due to RDP_NO_AUTH";
        return true;
    }

    const QString effectiveUser = normalizeUsername(username);

    // 1. Developer/testing override via environment variable
    QString envPassword = qEnvironmentVariable("RDP_PASSWORD");
    if (!envPassword.isEmpty()) {
        QByteArray passUtf8 = password.toUtf8();
        QByteArray envUtf8 = envPassword.toUtf8();
        bool passwordMatches = constantTimeEquals(passUtf8, envUtf8);
        OPENSSL_cleanse(passUtf8.data(), static_cast<size_t>(passUtf8.size()));
        OPENSSL_cleanse(envUtf8.data(), static_cast<size_t>(envUtf8.size()));

        const QStringList allowed = allowedUsernames();
        bool userAllowed = allowed.isEmpty() || allowed.contains(effectiveUser, Qt::CaseInsensitive);

        if (passwordMatches && userAllowed) {
            qInfo() << "Authenticated using RDP_PASSWORD override for user:" << effectiveUser;
            return true;
        }
        if (passwordMatches && !userAllowed) {
            qWarning() << "Rejected RDP_PASSWORD login for disallowed user:" << effectiveUser;
            return false;
        }
    }

    if (password.isEmpty() || effectiveUser.isEmpty()) {
        qWarning() << "Empty password or username provided, rejecting authentication for user:" << effectiveUser;
        if (envPassword.isEmpty()) {
            qInfo() << "Notice: For Windows mstsc client compatibility, set RDP_PASSWORD in ~/.config/wayrdp.env to enable native Network Level Authentication (NLA).";
        }
        return false;
    }

    // 2. PAM system credentials check
    qInfo() << "Authenticating user" << effectiveUser << "via PAM...";
    pam_handle_t* pamh = nullptr;
    PamUserData userdata{ effectiveUser.toUtf8(), password.toUtf8() };
    struct pam_conv conv = { pamConversation, &userdata };

    // Prefer wayrdp, krdp, krdpserver, or login PAM service
    const char* pamService = "login";
    if (QFile::exists("/etc/pam.d/wayrdp")) {
        pamService = "wayrdp";
    } else if (QFile::exists("/etc/pam.d/krdp")) {
        pamService = "krdp";
    } else if (QFile::exists("/etc/pam.d/krdpserver")) {
        pamService = "krdpserver";
    }

    int retval = pam_start(pamService, userdata.username.constData(), &conv, &pamh);
    if (retval != PAM_SUCCESS) {
        qWarning() << "pam_start failed with code" << retval;
        return false;
    }

    retval = pam_authenticate(pamh, 0);
    bool success = (retval == PAM_SUCCESS);
    if (success) {
        retval = pam_acct_mgmt(pamh, 0);
        success = (retval == PAM_SUCCESS);
        if (!success) {
            qWarning() << "pam_acct_mgmt failed with code" << retval << "-" << pam_strerror(pamh, retval);
        }
    } else {
        qWarning() << "pam_authenticate failed with code" << retval << "-" << pam_strerror(pamh, retval);
    }

    pam_end(pamh, retval);
    return success;
}

QString AuthManager::setupSamDatabase()
{
    QString rdpPassword = qEnvironmentVariable("RDP_PASSWORD");
    if (rdpPassword.isEmpty() || isNoAuthEnabled()) {
        return QString();
    }

    ensureOpenSslProviders();

    QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimeDir.isEmpty()) {
        runtimeDir = QString("/run/user/%1").arg(getuid());
    }
    const QString samDir = runtimeDir + "/wayrdp";
    QDir().mkpath(samDir);
    ::chmod(samDir.toUtf8().constData(), 0700);

    QString samFilePath = samDir + "/sam";
    int fd = ::open(samFilePath.toUtf8().constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        qWarning() << "Failed to open SAM database file for writing:" << samFilePath;
        return QString();
    }

    QFile samFile;
    if (!samFile.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        qWarning() << "Failed to wrap SAM database fd for writing:" << samFilePath;
        ::close(fd);
        QFile::remove(samFilePath);
        return QString();
    }
    samFile.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);

    // NTLM hashes use UTF-16LE (NTOWFv1W), matching Windows mstsc CredSSP encoding.
    // Pass non-const LPWSTR (.data()) for compatibility with WinPR < 3.16 (e.g., Debian 13 WinPR 3.15.0).
    const QStringList users = allowedUsernames();
    QVector<char16_t> passUtf16(rdpPassword.length());
    memcpy(passUtf16.data(), rdpPassword.utf16(), static_cast<size_t>(rdpPassword.length()) * sizeof(char16_t));

    BYTE hash[16] = {0};
    BOOL hashOk = NTOWFv1W(reinterpret_cast<LPWSTR>(passUtf16.data()),
                           static_cast<UINT32>(passUtf16.size() * sizeof(char16_t)), hash);
    if (!passUtf16.isEmpty()) {
        OPENSSL_cleanse(passUtf16.data(), static_cast<size_t>(passUtf16.size()) * sizeof(char16_t));
    }
    if (!hashOk) {
        qWarning() << "NTOWFv1W failed to compute NTLM hash";
        OPENSSL_cleanse(hash, sizeof(hash));
        samFile.close();
        QFile::remove(samFilePath);
        return QString();
    }

    QString hexHash;
    hexHash.reserve(32);
    for (int i = 0; i < 16; ++i) {
        hexHash.append(QString::asprintf("%02x", hash[i]));
    }
    OPENSSL_cleanse(hash, sizeof(hash));

    QTextStream out(&samFile);
    for (const QString& user : users) {
        out << user << ":::" << hexHash << ":::\n";
    }
    out.flush();
    samFile.close();
    qInfo() << "NLA SAM database generated at" << samFilePath << "for users:" << users;
    return samFilePath;
}

void AuthManager::cleanupSamDatabase(QString& samFilePath)
{
    if (!samFilePath.isEmpty() && QFile::exists(samFilePath)) {
        QFile::remove(samFilePath);
        samFilePath.clear();
    }
}
