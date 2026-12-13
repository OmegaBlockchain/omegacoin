// Copyright (c) 2024 The OmegaCoin developers
// Distributed under the MIT/X11 software licence, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/snapshotrecovery.h>

#include <crypto/sha256.h>
#include <util/system.h>

#include <QByteArray>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QKeyEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QThread>
#include <QUrl>
#include <QVBoxLayout>
#include <QtGlobal>

#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

namespace fs = boost::filesystem;

static const char* SNAPSHOT_URL = "https://omegablockchain.net/omegasnapshot.zip";
static const qint64 MIN_SNAPSHOT_BYTES = 1900LL * 1024 * 1024;
static const qint64 MAX_DOWNLOAD_BYTES = 8LL * 1024 * 1024 * 1024;
static const qint64 DOWNLOAD_STALL_MS = 60000;
static const int MAX_RETRIES = 1;
static const char* BLOCKCHAIN_DIRS[] = {"blocks", "chainstate", "evodb", "indexes", "llmq", "smsgdb", NULL};
static const char* BLOCKCHAIN_DELETE_DIRS[] = {"database", "sporks", NULL};
static const char* OPTIONAL_BLOCKCHAIN_DIRS[] = {"zerocoin", NULL};

struct KnownSnapshot {
    unsigned char sha256[CSHA256::OUTPUT_SIZE];
    qint64 size; // bytes; 0 if not recorded
};

// Snapshots this build trusts, newest first. Entry 0 is the current snapshot,
// the one SNAPSHOT_URL is expected to serve. Older entries stay listed so a
// snapshot the user already holds (or an older one the server still serves)
// is recognised as genuine, only outdated. To publish a new snapshot, insert
// it as entry 0 and keep the rest. List only snapshots whose tip lies on the
// valid chain under this build's consensus rules.
static const KnownSnapshot KNOWN_SNAPSHOTS[] = {
    // 2026-12-13
    {{0xb4, 0xc9, 0x5d, 0xfa, 0x46, 0xf2, 0x29, 0x4a,
      0xa8, 0xdb, 0xc3, 0xe3, 0x7f, 0xfb, 0x8a, 0x05,
      0x0b, 0xf8, 0x6b, 0xba, 0xca, 0xff, 0x8b, 0x7d,
      0xd8, 0xf0, 0x06, 0x34, 0xba, 0xc0, 0xad, 0x4a},
     2183462308LL},
    // 2026-05-11 (pinned by 0.20.9)
    {{0x85, 0xb7, 0x2a, 0xd8, 0x99, 0x56, 0x3f, 0x01,
      0x21, 0x42, 0x3c, 0xe2, 0xd3, 0xfb, 0xa8, 0xeb,
      0xbc, 0xed, 0x6b, 0xff, 0x06, 0x4e, 0x3c, 0x09,
      0x2c, 0xd2, 0xca, 0xd2, 0xf1, 0xbe, 0x8e, 0x4e},
     0},
};
static const size_t KNOWN_SNAPSHOT_COUNT = sizeof(KNOWN_SNAPSHOTS) / sizeof(KNOWN_SNAPSHOTS[0]);
static_assert(sizeof(KNOWN_SNAPSHOTS) / sizeof(KNOWN_SNAPSHOTS[0]) >= 1, "at least the current snapshot must be listed");

enum class SnapshotMatch {
    Current,    // entry 0: the latest snapshot this build knows
    Historical, // an older listed snapshot: genuine, but outdated
    Unknown     // not listed: newer than this build, damaged, or not genuine
};

static SnapshotMatch MatchKnownSnapshot(const unsigned char* digest)
{
    for (size_t i = 0; i < KNOWN_SNAPSHOT_COUNT; ++i) {
        if (std::memcmp(digest, KNOWN_SNAPSHOTS[i].sha256, CSHA256::OUTPUT_SIZE) == 0)
            return i == 0 ? SnapshotMatch::Current : SnapshotMatch::Historical;
    }
    return SnapshotMatch::Unknown;
}

// Shown whenever a snapshot matches no listed hash.
static QString UnknownSnapshotError()
{
    return QCoreApplication::translate("SnapshotRecoveryDialog",
        "Snapshot verification failed: the file does not match any snapshot known to this wallet version. "
        "Either this wallet is outdated, or the file is damaged or not genuine. "
        "Please update Omega Core to the latest version from https://omegablockchain.net and try again.");
}

static QString SRTr(const char* sourceText)
{
    return QCoreApplication::translate("SnapshotRecoveryDialog", sourceText);
}

static QEvent::Type SnapshotRecoveryEventType()
{
    static int type = QEvent::registerEventType();
    return static_cast<QEvent::Type>(type);
}

class SnapshotRecoveryEvent : public QEvent
{
public:
    enum Kind {
        Status,
        Progress,
        CancelLocked,
        OldSnapshotFound,
        HistoricalSnapshotFound,
        Finished
    };

    SnapshotRecoveryEvent(Kind kind, const QString& message, int progress, bool success, bool cancelled, const QString& zipPath = QString())
        : QEvent(SnapshotRecoveryEventType()),
          kind(kind),
          message(message),
          progress(progress),
          success(success),
          cancelled(cancelled),
          zipPath(zipPath)
    {
    }

    Kind kind;
    QString message;
    int progress;
    bool success;
    bool cancelled;
    QString zipPath;
};

static quint16 ReadLE16(const unsigned char* p)
{
    return static_cast<quint16>(p[0]) | (static_cast<quint16>(p[1]) << 8);
}

static quint32 ReadLE32(const unsigned char* p)
{
    return static_cast<quint32>(p[0]) |
           (static_cast<quint32>(p[1]) << 8) |
           (static_cast<quint32>(p[2]) << 16) |
           (static_cast<quint32>(p[3]) << 24);
}

static unsigned char LowerByte(unsigned char c)
{
    return static_cast<unsigned char>(std::tolower(c));
}

static std::string PathForCompare(const fs::path& path)
{
    std::string out = path.generic_string();
    while (out.size() > 1 && out[out.size() - 1] == '/')
        out.erase(out.size() - 1);
#if defined(WIN32)
    std::transform(out.begin(), out.end(), out.begin(), LowerByte);
#endif
    return out;
}

static bool IsPathInsideOrEqual(const fs::path& base, const fs::path& candidate)
{
    std::string baseStr = PathForCompare(base);
    std::string candidateStr = PathForCompare(candidate);
    if (candidateStr == baseStr)
        return true;
    if (baseStr.empty())
        return false;
    baseStr += "/";
    return candidateStr.compare(0, baseStr.size(), baseStr) == 0;
}

static bool CanonicalDirectory(const fs::path& path, fs::path& canonical, QString& error)
{
    boost::system::error_code ec;
    canonical = fs::canonical(path, ec);
    if (ec) {
        error = SRTr("Cannot resolve data directory: %1").arg(QString::fromStdString(ec.message()));
        return false;
    }
    if (!fs::is_directory(canonical, ec) || ec) {
        error = SRTr("Data directory is not a directory.");
        return false;
    }
    return true;
}

static bool IsAllowedTopLevel(const QByteArray& top)
{
    for (int i = 0; BLOCKCHAIN_DIRS[i] != NULL; ++i) {
        if (top == BLOCKCHAIN_DIRS[i])
            return true;
    }
    for (int i = 0; BLOCKCHAIN_DELETE_DIRS[i] != NULL; ++i) {
        if (top == BLOCKCHAIN_DELETE_DIRS[i])
            return true;
    }
    for (int i = 0; OPTIONAL_BLOCKCHAIN_DIRS[i] != NULL; ++i) {
        if (top == OPTIONAL_BLOCKCHAIN_DIRS[i])
            return true;
    }
    return false;
}

static bool ValidateArchiveEntryName(const QByteArray& name, QString& error)
{
    if (name.isEmpty()) {
        error = SRTr("Snapshot archive contains an empty path.");
        return false;
    }
    if (name.indexOf('\0') >= 0 || name.indexOf('\r') >= 0 || name.indexOf('\n') >= 0) {
        error = SRTr("Snapshot archive contains an invalid path.");
        return false;
    }
    if (name.startsWith("/") || name.startsWith("\\") || name.indexOf('\\') >= 0 || name.indexOf(':') >= 0) {
        error = SRTr("Snapshot archive contains an absolute or platform-specific path: %1")
                    .arg(QString::fromLocal8Bit(name));
        return false;
    }

    const bool trailingDirectory = name.endsWith("/");
    QList<QByteArray> parts = name.split('/');
    QList<QByteArray> cleanParts;
    for (int i = 0; i < parts.size(); ++i) {
        if (parts[i].isEmpty()) {
            if (trailingDirectory && i == parts.size() - 1)
                continue;
            error = SRTr("Snapshot archive contains an invalid path segment: %1")
                        .arg(QString::fromLocal8Bit(name));
            return false;
        }
        if (parts[i] == "." || parts[i] == "..") {
            error = SRTr("Snapshot archive contains path traversal: %1").arg(QString::fromLocal8Bit(name));
            return false;
        }
        cleanParts.push_back(parts[i]);
    }

    if (cleanParts.isEmpty() || !IsAllowedTopLevel(cleanParts[0])) {
        error = SRTr("Snapshot archive contains an unexpected top-level path: %1")
                    .arg(QString::fromLocal8Bit(name));
        return false;
    }
    if (cleanParts.size() == 1 && !trailingDirectory) {
        error = SRTr("Snapshot archive replaces a blockchain directory with a file: %1")
                    .arg(QString::fromLocal8Bit(name));
        return false;
    }
    return true;
}

static bool ValidateZipFileTypes(quint16 versionMadeBy, quint32 externalAttributes, const QByteArray& name, QString& error)
{
    const int hostSystem = versionMadeBy >> 8;
    if (hostSystem != 3 && hostSystem != 19)
        return true;

    const quint32 mode = externalAttributes >> 16;
    const quint32 type = mode & 0170000;
    if (type == 0)
        return true;
    if (type == 0120000) {
        error = SRTr("Snapshot archive contains a symlink: %1").arg(QString::fromLocal8Bit(name));
        return false;
    }
    if (type != 0100000 && type != 0040000) {
        error = SRTr("Snapshot archive contains a special filesystem entry: %1")
                    .arg(QString::fromLocal8Bit(name));
        return false;
    }
    return true;
}

static bool ValidateZipArchive(const QString& zipPath, const fs::path& extractionRoot, QString& error)
{
    QFile file(zipPath);
    if (!file.open(QIODevice::ReadOnly)) {
        error = SRTr("Cannot open snapshot archive for validation.");
        return false;
    }

    const qint64 fileSize = file.size();
    if (fileSize < 22) {
        error = SRTr("Snapshot archive is too small.");
        return false;
    }

    const qint64 tailSize = std::min<qint64>(fileSize, 65557);
    if (!file.seek(fileSize - tailSize)) {
        error = SRTr("Cannot read snapshot archive directory.");
        return false;
    }
    QByteArray tail = file.read(tailSize);
    if (tail.size() != tailSize) {
        error = SRTr("Cannot read snapshot archive directory.");
        return false;
    }

    int eocd = -1;
    for (int i = tail.size() - 22; i >= 0; --i) {
        if (ReadLE32(reinterpret_cast<const unsigned char*>(tail.constData() + i)) == 0x06054b50) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) {
        error = SRTr("Snapshot archive central directory not found.");
        return false;
    }

    const unsigned char* eocdPtr = reinterpret_cast<const unsigned char*>(tail.constData() + eocd);
    const quint16 diskNumber = ReadLE16(eocdPtr + 4);
    const quint16 centralDisk = ReadLE16(eocdPtr + 6);
    const quint16 diskEntries = ReadLE16(eocdPtr + 8);
    const quint16 totalEntries = ReadLE16(eocdPtr + 10);
    const quint32 centralSize = ReadLE32(eocdPtr + 12);
    const quint32 centralOffset = ReadLE32(eocdPtr + 16);
    const quint16 zipCommentLength = ReadLE16(eocdPtr + 20);

    if (eocd + 22 + zipCommentLength != tail.size()) {
        error = SRTr("Snapshot archive has trailing data after the central directory.");
        return false;
    }
    if (diskNumber != 0 || centralDisk != 0 || diskEntries != totalEntries) {
        error = SRTr("Multi-disk snapshot archives are not supported.");
        return false;
    }
    if (totalEntries == 0 || totalEntries == 0xffff || centralSize == 0xffffffff || centralOffset == 0xffffffff) {
        error = SRTr("Unsupported snapshot archive format.");
        return false;
    }
    if (static_cast<quint64>(centralOffset) + centralSize > static_cast<quint64>(fileSize)) {
        error = SRTr("Snapshot archive central directory is outside the file.");
        return false;
    }

    if (!file.seek(centralOffset)) {
        error = SRTr("Cannot seek to snapshot archive central directory.");
        return false;
    }

    boost::system::error_code ec;
    const fs::path canonicalRoot = fs::canonical(extractionRoot, ec);
    if (ec) {
        error = SRTr("Cannot resolve snapshot staging directory: %1").arg(QString::fromStdString(ec.message()));
        return false;
    }

    for (quint16 entry = 0; entry < totalEntries; ++entry) {
        QByteArray fixed = file.read(46);
        if (fixed.size() != 46 ||
            ReadLE32(reinterpret_cast<const unsigned char*>(fixed.constData())) != 0x02014b50) {
            error = SRTr("Snapshot archive central directory is corrupt.");
            return false;
        }

        const unsigned char* ptr = reinterpret_cast<const unsigned char*>(fixed.constData());
        const quint16 versionMadeBy = ReadLE16(ptr + 4);
        const quint16 flags = ReadLE16(ptr + 8);
        const quint16 nameLength = ReadLE16(ptr + 28);
        const quint16 extraLength = ReadLE16(ptr + 30);
        const quint16 entryCommentLength = ReadLE16(ptr + 32);
        const quint32 externalAttributes = ReadLE32(ptr + 38);

        QByteArray name = file.read(nameLength);
        if (name.size() != nameLength) {
            error = SRTr("Snapshot archive entry name is truncated.");
            return false;
        }
        if ((flags & 1) != 0) {
            error = SRTr("Encrypted snapshot archive entries are not supported.");
            return false;
        }
        if (!ValidateArchiveEntryName(name, error) || !ValidateZipFileTypes(versionMadeBy, externalAttributes, name, error))
            return false;

        fs::path destination = canonicalRoot;
        QList<QByteArray> parts = name.split('/');
        for (int i = 0; i < parts.size(); ++i) {
            if (!parts[i].isEmpty())
                destination /= parts[i].constData();
        }
        fs::path absoluteDestination = fs::absolute(destination, canonicalRoot);
        if (!IsPathInsideOrEqual(canonicalRoot, absoluteDestination)) {
            error = SRTr("Snapshot archive entry escapes the staging directory: %1")
                        .arg(QString::fromLocal8Bit(name));
            return false;
        }

        if (!file.seek(file.pos() + extraLength + entryCommentLength)) {
            error = SRTr("Snapshot archive central directory is truncated.");
            return false;
        }
    }

    return true;
}

static bool ValidateExistingPathInside(const fs::path& base, const fs::path& path, bool missingOk, QString& error)
{
    boost::system::error_code ec;
    fs::file_status st = fs::symlink_status(path, ec);
    if (st.type() == fs::file_not_found ||
        (ec && ec == boost::system::errc::no_such_file_or_directory)) {
        if (missingOk)
            return true;
        error = SRTr("Required path is missing: %1").arg(QString::fromStdString(path.string()));
        return false;
    }
    if (ec) {
        error = SRTr("Cannot inspect %1: %2").arg(QString::fromStdString(path.string()),
                                                  QString::fromStdString(ec.message()));
        return false;
    }
    if (!fs::exists(st))
        return missingOk;
    if (fs::is_symlink(st)) {
        error = SRTr("Refusing to operate on symlink: %1").arg(QString::fromStdString(path.string()));
        return false;
    }

    fs::path canonical = fs::canonical(path, ec);
    if (ec) {
        error = SRTr("Cannot resolve %1: %2").arg(QString::fromStdString(path.string()),
                                                  QString::fromStdString(ec.message()));
        return false;
    }
    if (!IsPathInsideOrEqual(base, canonical)) {
        error = SRTr("Path escapes the data directory: %1").arg(QString::fromStdString(path.string()));
        return false;
    }
    return true;
}

static bool ValidateTreeInside(const fs::path& base, const fs::path& path, bool missingOk, QString& error)
{
    if (!ValidateExistingPathInside(base, path, missingOk, error))
        return false;

    boost::system::error_code ec;
    fs::file_status st = fs::symlink_status(path, ec);
    if (ec || !fs::exists(st))
        return missingOk;
    if (!fs::is_directory(st))
        return true;

    fs::directory_iterator it(path, ec);
    fs::directory_iterator end;
    if (ec) {
        error = SRTr("Cannot read directory %1: %2").arg(QString::fromStdString(path.string()),
                                                        QString::fromStdString(ec.message()));
        return false;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            error = SRTr("Cannot iterate directory %1: %2").arg(QString::fromStdString(path.string()),
                                                               QString::fromStdString(ec.message()));
            return false;
        }
        if (!ValidateTreeInside(base, it->path(), false, error))
            return false;
    }
    return true;
}

static bool SafeRemovePath(const fs::path& base, const fs::path& path, bool missingOk, QString& error)
{
    if (!ValidateExistingPathInside(base, path, missingOk, error))
        return false;

    boost::system::error_code ec;
    fs::file_status st = fs::symlink_status(path, ec);
    if (ec || !fs::exists(st))
        return missingOk;

    if (fs::is_directory(st)) {
        fs::directory_iterator it(path, ec);
        fs::directory_iterator end;
        if (ec) {
            error = SRTr("Cannot read directory %1: %2").arg(QString::fromStdString(path.string()),
                                                            QString::fromStdString(ec.message()));
            return false;
        }
        for (; it != end; it.increment(ec)) {
            if (ec) {
                error = SRTr("Cannot iterate directory %1: %2").arg(QString::fromStdString(path.string()),
                                                                   QString::fromStdString(ec.message()));
                return false;
            }
            if (!SafeRemovePath(base, it->path(), false, error))
                return false;
        }
    }

    if (!ValidateExistingPathInside(base, path, false, error))
        return false;
    fs::remove(path, ec);
    if (ec) {
        error = SRTr("Cannot remove %1: %2").arg(QString::fromStdString(path.string()),
                                                QString::fromStdString(ec.message()));
        return false;
    }
    return true;
}

static bool DeleteBlockchainDirs(const fs::path& canonicalDataDir, QString& error)
{
    for (int i = 0; BLOCKCHAIN_DIRS[i] != NULL; ++i) {
        if (!ValidateTreeInside(canonicalDataDir, canonicalDataDir / BLOCKCHAIN_DIRS[i], true, error))
            return false;
    }
    for (int i = 0; BLOCKCHAIN_DELETE_DIRS[i] != NULL; ++i) {
        if (!ValidateTreeInside(canonicalDataDir, canonicalDataDir / BLOCKCHAIN_DELETE_DIRS[i], true, error))
            return false;
    }
    for (int i = 0; BLOCKCHAIN_DIRS[i] != NULL; ++i) {
        if (!SafeRemovePath(canonicalDataDir, canonicalDataDir / BLOCKCHAIN_DIRS[i], true, error))
            return false;
    }
    for (int i = 0; BLOCKCHAIN_DELETE_DIRS[i] != NULL; ++i) {
        if (!SafeRemovePath(canonicalDataDir, canonicalDataDir / BLOCKCHAIN_DELETE_DIRS[i], true, error))
            return false;
    }
    return true;
}

static bool FindUnzip(QString& unzipBin, QString& error)
{
#if defined(WIN32)
    // Windows ships no unzip. Windows 10 1803+ ships bsdtar (libarchive) as
    // System32\tar.exe, which extracts ZIP archives. Use its absolute path:
    // never a tar.exe from PATH or the working directory (an MSYS/Git GNU tar
    // cannot read ZIP and treats "C:" as a remote host).
    wchar_t systemDir[MAX_PATH];
    const UINT len = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        error = SRTr("Cannot locate the Windows system directory.");
        return false;
    }
    const QString tarPath = QDir(QString::fromWCharArray(systemDir, static_cast<int>(len)))
                                .filePath(QStringLiteral("tar.exe"));
    if (!QFileInfo(tarPath).isFile()) {
        error = SRTr("Cannot find tar.exe in the Windows system directory. "
                     "Windows 10 version 1803 or later is required for snapshot recovery.");
        return false;
    }
    unzipBin = tarPath;
    return true;
#else
    QStringList candidates;
    candidates << "/usr/bin/unzip" << "/usr/local/bin/unzip";
    for (int i = 0; i < candidates.size(); ++i) {
        QFileInfo fi(candidates[i]);
        if (fi.isFile() && fi.isExecutable()) {
            unzipBin = candidates[i];
            return true;
        }
    }
    unzipBin = QString("unzip");
    QProcess proc;
    proc.start(unzipBin, QStringList() << "-v");
    if (!proc.waitForStarted(5000) || !proc.waitForFinished(5000)) {
        error = SRTr("Cannot find unzip executable.");
        return false;
    }
    return true;
#endif
}

class SnapshotRecoveryThread : public QThread
{
public:
    SnapshotRecoveryThread(const fs::path& dataDir, QAtomicInt* cancelFlag, QObject* receiver,
                           QSemaphore* decisionSemaphore, QAtomicInt* userDecision)
        : QThread(0),
          m_dataDir(dataDir),
          m_cancelFlag(cancelFlag),
          m_receiver(receiver),
          m_decisionSemaphore(decisionSemaphore),
          m_userDecision(userDecision)
    {
    }

    bool isCancelRequested() const
    {
        return m_cancelFlag && m_cancelFlag->loadAcquire() != 0;
    }

protected:
    void run()
    {
        QString error;
        if (isCancelRequested()) {
            finishCancelled();
            return;
        }
        fs::path canonicalDataDir;
        if (!CanonicalDirectory(m_dataDir, canonicalDataDir, error)) {
            finish(false, error);
            return;
        }

        const QString persistentZipPath = QString::fromStdString((canonicalDataDir / "omegasnapshot.zip").string());
        QString zipPath;
        bool reusedExisting = false;

        // Always work from a temporary copy; persistent zip is input cache only (TOCTOU guard).
        // Use the data dir so the copy stays on the same partition (avoids /tmp space issues).
        QTemporaryDir workDir(QString::fromStdString((canonicalDataDir / ".snapshot-work-XXXXXX").string()));
        if (!workDir.isValid()) {
            finish(false, SRTr("Cannot create secure temporary download directory."));
            return;
        }

        if (QFileInfo(persistentZipPath).isFile()) {
            const QString tempCopyPath = workDir.path() + QLatin1String("/snapshot-copy.zip");
            postStatus(SRTr("Copying cached snapshot..."));
            if (QFile::copy(persistentZipPath, tempCopyPath)) {
                postStatus(SRTr("Verifying cached snapshot..."));
                postProgress(40);
                QString verifyError;
                SnapshotMatch match = SnapshotMatch::Unknown;
                const bool readable = verifyDownload(tempCopyPath, verifyError, match);
                if (readable && match == SnapshotMatch::Current) {
                    zipPath = tempCopyPath;
                    reusedExisting = true;
                } else if (readable && match == SnapshotMatch::Historical) {
                    // Genuine but outdated: the user chooses between a quick
                    // restore (the node then syncs the missing blocks) and a
                    // fresh download of the latest snapshot.
                    LogPrintf("SnapshotRecovery: cached snapshot is an older known snapshot\n");
                    postHistoricalSnapshotFound();
                    m_decisionSemaphore->acquire();
                    if (isCancelRequested()) {
                        QFile::remove(tempCopyPath);
                        finishCancelled();
                        return;
                    }
                    if (m_userDecision->loadAcquire() != 0) {
                        zipPath = tempCopyPath;
                        reusedExisting = true;
                        postStatus(SRTr("Using the saved older snapshot..."));
                    } else {
                        QFile::remove(tempCopyPath);
                        QFile::remove(persistentZipPath);
                    }
                } else {
                    if (readable)
                        verifyError = UnknownSnapshotError();
                    LogPrintf("SnapshotRecovery: cached snapshot rejected: %s\n", verifyError.toStdString());
                    QFile::remove(tempCopyPath);
                    postOldSnapshotFound();
                    m_decisionSemaphore->acquire();
                    if (isCancelRequested()) {
                        finishCancelled();
                        return;
                    }
                    if (m_userDecision->loadAcquire() != 0) {
                        QFile::remove(persistentZipPath);
                    } else {
                        const QString oldPath = QString::fromStdString((canonicalDataDir / "omegasnapshotold.zip").string());
                        QFile::remove(oldPath);
                        if (!QFile::rename(persistentZipPath, oldPath)) {
                            LogPrintf("SnapshotRecovery: cannot rename old snapshot, deleting\n");
                            QFile::remove(persistentZipPath);
                        }
                    }
                }
            } else {
                LogPrintf("SnapshotRecovery: cannot copy cached snapshot, re-downloading\n");
                QFile::remove(persistentZipPath);
            }
        }

        if (!reusedExisting) {
            if (isCancelRequested()) {
                finishCancelled();
                return;
            }
            if (!downloadSnapshot(workDir.path(), zipPath, error)) {
                if (isCancelRequested())
                    finishCancelled();
                else
                    finish(false, error);
                return;
            }
            postStatus(SRTr("Verifying checksum..."));
            postProgress(80);
            SnapshotMatch match = SnapshotMatch::Unknown;
            if (!verifyDownload(zipPath, error, match)) {
                QFile::remove(zipPath);
                finish(false, error);
                return;
            }
            if (match == SnapshotMatch::Unknown) {
                LogPrintf("SnapshotRecovery: SHA256 matches no known snapshot\n");
                QFile::remove(zipPath);
                finish(false, UnknownSnapshotError());
                return;
            }
            if (match == SnapshotMatch::Historical) {
                // The server still serves an older snapshot than this build
                // knows. It is genuine and downloading again would fetch the
                // same file, so use it; the node syncs the missing blocks.
                LogPrintf("SnapshotRecovery: server snapshot is an older known snapshot, using it\n");
                postStatus(SRTr("The server snapshot is older than expected but genuine; using it..."));
            }
        }

        // Beyond this point operations are filesystem-mutating and not safely cancellable.
        postCancelLocked();

        QTemporaryDir stagingDir(QString::fromStdString((canonicalDataDir / ".snapshot-recovery-XXXXXX").string()));
        if (!stagingDir.isValid()) {
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, SRTr("Cannot create secure snapshot staging directory."), savedZip);
            return;
        }

        fs::path canonicalStagingDir;
        if (!CanonicalDirectory(fs::path(stagingDir.path().toStdString()), canonicalStagingDir, error) ||
            !IsPathInsideOrEqual(canonicalDataDir, canonicalStagingDir)) {
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, SRTr("Snapshot staging directory escapes the data directory."), savedZip);
            return;
        }

        postStatus(SRTr("Validating snapshot archive..."));
        postProgress(84);
        if (!ValidateZipArchive(zipPath, canonicalStagingDir, error)) {
            QFile::remove(zipPath);
            finish(false, error);
            return;
        }

        postStatus(SRTr("Extracting snapshot..."));
        postProgress(88);
        if (!extractSnapshot(zipPath, QString::fromStdString(canonicalStagingDir.string()), error)) {
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, error, savedZip);
            return;
        }

        if (!validateExtractedSnapshot(canonicalStagingDir, error)) {
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, error, savedZip);
            return;
        }

        postStatus(SRTr("Removing existing blockchain directories..."));
        postProgress(94);
        if (!DeleteBlockchainDirs(canonicalDataDir, error)) {
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, error, savedZip);
            return;
        }

        postStatus(SRTr("Installing snapshot..."));
        postProgress(97);
        if (!installSnapshot(canonicalDataDir, canonicalStagingDir, error)) {
            QString cleanupError;
            if (!DeleteBlockchainDirs(canonicalDataDir, cleanupError))
                LogPrintf("SnapshotRecovery: cleanup after failed install also failed: %s\n", cleanupError.toStdString());
            const QString savedZip = reusedExisting ? persistentZipPath : preserveVerifiedZip(zipPath, persistentZipPath);
            finish(false, error, savedZip);
            return;
        }

        if (!reusedExisting) {
            QFile::remove(persistentZipPath);
            bool persisted = QFile::rename(zipPath, persistentZipPath);
            if (!persisted) {
                LogPrintf("SnapshotRecovery: cannot move snapshot to %s, copying instead\n",
                          persistentZipPath.toStdString());
                persisted = QFile::copy(zipPath, persistentZipPath);
                if (persisted)
                    QFile::remove(zipPath);
            }
            finish(true, persisted ? persistentZipPath : QString());
        } else {
            finish(true, persistentZipPath);
        }
    }

private:
    void postStatus(const QString& message)
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::Status, message, -1, false, false));
    }

    void postProgress(int progress)
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::Progress, QString(), progress, false, false));
    }

    void postCancelLocked()
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::CancelLocked, QString(), -1, false, false));
    }

    void postOldSnapshotFound()
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::OldSnapshotFound, QString(), -1, false, false));
    }

    void postHistoricalSnapshotFound()
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::HistoricalSnapshotFound, QString(), -1, false, false));
    }

    void finish(bool success, const QString& message, const QString& zipPath = QString())
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::Finished, message, success ? 100 : -1, success, false, zipPath));
    }

    void finishCancelled()
    {
        QCoreApplication::postEvent(m_receiver, new SnapshotRecoveryEvent(SnapshotRecoveryEvent::Finished, QString(), -1, false, true));
    }

    // Moves a verified zip to persistentZipPath so it survives workDir cleanup.
    // Returns the path on success, empty string on failure (zip is deleted).
    static QString preserveVerifiedZip(const QString& zipPath, const QString& persistentZipPath)
    {
        QFile::remove(persistentZipPath);
        if (QFile::rename(zipPath, persistentZipPath))
            return persistentZipPath;
        if (QFile::copy(zipPath, persistentZipPath)) {
            QFile::remove(zipPath);
            return persistentZipPath;
        }
        LogPrintf("SnapshotRecovery: cannot preserve verified zip after failure\n");
        QFile::remove(zipPath);
        return QString();
    }

    static bool FindCurl(QString& curlBin, QString& error)
    {
        QStringList candidates;
        candidates << "/usr/bin/curl" << "/usr/local/bin/curl";
        for (int i = 0; i < candidates.size(); ++i) {
            QFileInfo fi(candidates[i]);
            if (fi.isFile() && fi.isExecutable()) {
                curlBin = candidates[i];
                return true;
            }
        }
        curlBin = QString("curl");
        QProcess proc;
        proc.start(curlBin, QStringList() << "--version");
        if (!proc.waitForStarted(5000) || !proc.waitForFinished(5000)) {
            error = SRTr("Cannot find curl executable. Install curl to enable snapshot download.");
            return false;
        }
        return true;
    }

    bool downloadSnapshot(const QString& tempDir, QString& zipPath, QString& error)
    {
        QString curlBin;
        if (!FindCurl(curlBin, error))
            return false;

        for (int attempt = 0; attempt <= MAX_RETRIES; ++attempt) {
            if (isCancelRequested()) {
                error = SRTr("Cancelled.");
                return false;
            }

            QTemporaryFile file(tempDir + QLatin1String("/snapshot-XXXXXX.zip"));
            file.setAutoRemove(false);
            if (!file.open()) {
                error = SRTr("Cannot create secure temporary snapshot file.");
                return false;
            }
            zipPath = file.fileName();
            file.close();

            postStatus(attempt == 0 ? SRTr("Downloading snapshot...")
                                    : SRTr("Download failed, retrying..."));
            postProgress(0);

            QProcess proc;
            QStringList args;
            args << "-L"
                 << "--fail"
                 << "--connect-timeout" << "30"
                 << "--max-time" << "3600"
                 << "--retry" << "0"
                 << "-o" << zipPath
                 << QString::fromLatin1(SNAPSHOT_URL);
            proc.start(curlBin, args);
            if (!proc.waitForStarted(30000)) {
                error = SRTr("Cannot start curl.");
                QFile::remove(zipPath);
                return false;
            }

            while (!proc.waitForFinished(500)) {
                if (isCancelRequested()) {
                    proc.kill();
                    proc.waitForFinished(10000);
                    QFile::remove(zipPath);
                    error = SRTr("Cancelled.");
                    return false;
                }
                const qint64 written = QFileInfo(zipPath).size();
                if (written > MAX_DOWNLOAD_BYTES) {
                    proc.kill();
                    proc.waitForFinished(10000);
                    QFile::remove(zipPath);
                    error = SRTr("Download exceeded the maximum allowed size.");
                    return false;
                }
                const qint64 expected = KNOWN_SNAPSHOTS[0].size > 0 ? KNOWN_SNAPSHOTS[0].size : MIN_SNAPSHOT_BYTES;
                postProgress(static_cast<int>(std::min(74LL, (written * 74LL) / expected)));
                postStatus(SRTr("Downloading snapshot: %1 MB").arg(written / (1024 * 1024)));
            }

            if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
                const QString stderrText = QString::fromLocal8Bit(proc.readAllStandardError()).trimmed();
                QFile::remove(zipPath);
                error = SRTr("Download failed (curl exit %1): %2").arg(proc.exitCode()).arg(stderrText);
                continue;
            }

            const qint64 written = QFileInfo(zipPath).size();
            if (written > MAX_DOWNLOAD_BYTES) {
                QFile::remove(zipPath);
                error = SRTr("Download exceeded the maximum allowed size.");
                return false;
            }
            return true;
        }
        return false;
    }

    // Hashes the file and reports which known snapshot it is. Returns false only
    // when the file cannot be checked (size, I/O); a hash that matches nothing
    // returns true with match == Unknown, and the caller decides.
    bool verifyDownload(const QString& zipPath, QString& error, SnapshotMatch& match)
    {
        match = SnapshotMatch::Unknown;
        QFileInfo fi(zipPath);
        if (!fi.exists() || fi.size() <= MIN_SNAPSHOT_BYTES) {
            error = SRTr("Snapshot verification failed: unexpected size.");
            return false;
        }

        QFile f(zipPath);
        if (!f.open(QIODevice::ReadOnly)) {
            error = SRTr("Cannot open snapshot file for verification.");
            return false;
        }

        CSHA256 ctx;
        char buf[65536];
        qint64 n;
        while ((n = f.read(buf, sizeof(buf))) > 0)
            ctx.Write(reinterpret_cast<const unsigned char*>(buf), static_cast<size_t>(n));
        if (f.error() != QFile::NoError) {
            error = SRTr("Cannot read snapshot file for verification: %1").arg(f.errorString());
            return false;
        }

        unsigned char digest[CSHA256::OUTPUT_SIZE];
        ctx.Finalize(digest);
        match = MatchKnownSnapshot(digest);
        return true;
    }

    bool extractSnapshot(const QString& zipPath, const QString& stagingPath, QString& error)
    {
        QString unzipBin;
        if (!FindUnzip(unzipBin, error))
            return false;

        QStringList args;
#if defined(WIN32)
        // bsdtar: -C needs an existing directory (QTemporaryDir created it);
        // it refuses ".." and absolute member paths unless -P is given.
        args << "-x" << "-f" << QDir::toNativeSeparators(zipPath)
             << "-C" << QDir::toNativeSeparators(stagingPath);
#else
        args << "-q" << zipPath << "-d" << stagingPath;
#endif
        QProcess proc;
        proc.start(unzipBin, args);
        if (!proc.waitForStarted(30000)) {
            error = SRTr("Cannot start unzip.");
            return false;
        }
        if (!proc.waitForFinished(600000)) {
            proc.kill();
            proc.waitForFinished(30000);
            error = SRTr("Snapshot extraction timed out.");
            LogPrintf("SnapshotRecovery: unzip timed out\n");
            return false;
        }
        if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            const QString stderrText = QString::fromLocal8Bit(proc.readAllStandardError());
            error = SRTr("Snapshot extraction failed: %1").arg(stderrText);
            LogPrintf("SnapshotRecovery: unzip exit %d stderr: %s\n", proc.exitCode(), stderrText.toStdString());
            return false;
        }
        return true;
    }

    bool validateExtractedSnapshot(const fs::path& canonicalStagingDir, QString& error)
    {
        if (!ValidateTreeInside(canonicalStagingDir, canonicalStagingDir, false, error))
            return false;

        for (int i = 0; BLOCKCHAIN_DIRS[i] != NULL; ++i) {
            fs::path dir = canonicalStagingDir / BLOCKCHAIN_DIRS[i];
            if (!ValidateExistingPathInside(canonicalStagingDir, dir, false, error))
                return false;
            boost::system::error_code ec;
            if (!fs::is_directory(dir, ec) || ec) {
                error = SRTr("Snapshot is missing required directory: %1").arg(BLOCKCHAIN_DIRS[i]);
                return false;
            }
        }
        return true;
    }

    bool installSnapshot(const fs::path& canonicalDataDir, const fs::path& canonicalStagingDir, QString& error)
    {
        for (int i = 0; BLOCKCHAIN_DIRS[i] != NULL; ++i) {
            fs::path source = canonicalStagingDir / BLOCKCHAIN_DIRS[i];
            fs::path destination = canonicalDataDir / BLOCKCHAIN_DIRS[i];
            if (!ValidateTreeInside(canonicalStagingDir, source, false, error))
                return false;
            boost::system::error_code ec;
            if (fs::exists(destination, ec)) {
                error = SRTr("Destination already exists during snapshot install: %1")
                            .arg(QString::fromStdString(destination.string()));
                return false;
            }
            fs::rename(source, destination, ec);
            if (ec) {
                error = SRTr("Cannot install snapshot directory %1: %2")
                            .arg(BLOCKCHAIN_DIRS[i], QString::fromStdString(ec.message()));
                return false;
            }
            if (!ValidateTreeInside(canonicalDataDir, destination, false, error))
                return false;
        }
        return true;
    }

    fs::path m_dataDir;
    QAtomicInt* m_cancelFlag;
    QObject* m_receiver;
    QSemaphore* m_decisionSemaphore;
    QAtomicInt* m_userDecision;
};

SnapshotRecoveryDialog::SnapshotRecoveryDialog(const boost::filesystem::path& dataDir, QWidget* parent)
    : QDialog(parent, Qt::Dialog),
      m_dataDir(dataDir),
      m_statusLabel(0),
      m_progressBar(0),
      m_cancelButton(0),
      m_worker(0),
      m_cancelRequested(0),
      m_decisionSemaphore(0),
      m_userDecision(0),
      m_success(false),
      m_cancelled(false)
{
    setWindowTitle(SRTr("Blockchain Recovery"));
    setWindowIcon(QIcon(":icons/dash"));
    setWindowFlags(windowFlags() & ~Qt::WindowCloseButtonHint);
    setMinimumWidth(440);
    setModal(true);

    QVBoxLayout* layout = new QVBoxLayout(this);

    m_statusLabel = new QLabel(SRTr("Blockchain data incomplete. Downloading snapshot..."), this);
    m_statusLabel->setWordWrap(true);
    layout->addWidget(m_statusLabel);

    m_progressBar = new QProgressBar(this);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    layout->addWidget(m_progressBar);

    QHBoxLayout* buttonRow = new QHBoxLayout();
    buttonRow->addStretch(1);
    m_cancelButton = new QPushButton(SRTr("Cancel"), this);
    m_cancelButton->setAutoDefault(false);
    connect(m_cancelButton, SIGNAL(clicked()), this, SLOT(reject()));
    buttonRow->addWidget(m_cancelButton);
    layout->addLayout(buttonRow);

    m_worker = new SnapshotRecoveryThread(m_dataDir, &m_cancelRequested, this, &m_decisionSemaphore, &m_userDecision);
    m_worker->start();
}

SnapshotRecoveryDialog::~SnapshotRecoveryDialog()
{
    if (m_worker) {
        m_cancelRequested.storeRelease(1);
        m_decisionSemaphore.release();
        m_worker->wait();
        delete m_worker;
        m_worker = 0;
    }
}

void SnapshotRecoveryDialog::closeEvent(QCloseEvent* event)
{
    if (m_worker) {
        event->ignore();
        return;
    }
    QDialog::closeEvent(event);
}

void SnapshotRecoveryDialog::keyPressEvent(QKeyEvent* event)
{
    if (event && event->key() == Qt::Key_Escape) {
        event->ignore();
        return;
    }
    QDialog::keyPressEvent(event);
}

void SnapshotRecoveryDialog::reject()
{
    if (!m_worker) {
        QDialog::reject();
        return;
    }
    if (!m_cancelButton || !m_cancelButton->isEnabled())
        return;
    m_cancelRequested.storeRelease(1);
    m_decisionSemaphore.release();
    m_cancelButton->setEnabled(false);
    m_cancelButton->setText(SRTr("Cancelling..."));
    m_statusLabel->setText(SRTr("Cancelling, please wait..."));
}

bool SnapshotRecoveryDialog::event(QEvent* event)
{
    if (event->type() != SnapshotRecoveryEventType())
        return QDialog::event(event);

    SnapshotRecoveryEvent* recoveryEvent = static_cast<SnapshotRecoveryEvent*>(event);
    if (recoveryEvent->kind == SnapshotRecoveryEvent::Status) {
        if (!m_cancelRequested.loadAcquire())
            m_statusLabel->setText(recoveryEvent->message);
    } else if (recoveryEvent->kind == SnapshotRecoveryEvent::Progress) {
        if (recoveryEvent->progress >= 0)
            m_progressBar->setValue(recoveryEvent->progress);
    } else if (recoveryEvent->kind == SnapshotRecoveryEvent::CancelLocked) {
        if (m_cancelButton) {
            m_cancelButton->setEnabled(false);
            m_cancelButton->hide();
        }
    } else if (recoveryEvent->kind == SnapshotRecoveryEvent::OldSnapshotFound) {
        QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            SRTr("Saved snapshot not recognised"),
            SRTr("The saved snapshot file does not match any snapshot known to this wallet version. "
                 "It may be newer than this wallet, damaged or not genuine, and will not be used.\n\n"
                 "Delete it? (No keeps it as omegasnapshotold.zip.) The latest snapshot will then be downloaded."),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::Yes);
        m_userDecision.storeRelease(reply == QMessageBox::Yes ? 1 : 0);
        m_decisionSemaphore.release();
    } else if (recoveryEvent->kind == SnapshotRecoveryEvent::HistoricalSnapshotFound) {
        if (m_cancelRequested.loadAcquire()) {
            // Cancel already released the worker; it will finish as cancelled.
            return true;
        }
        QMessageBox box(this);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(SRTr("Older snapshot found"));
        box.setText(SRTr("The saved snapshot is genuine but older than the latest snapshot known to this wallet."));
        box.setInformativeText(SRTr("Using it is quicker to start; the node then downloads the missing blocks, "
                                    "which takes longer the older the snapshot is."));
        QPushButton* useButton = box.addButton(SRTr("Use existing snapshot"), QMessageBox::AcceptRole);
        QPushButton* downloadButton = box.addButton(SRTr("Delete it and download the latest"), QMessageBox::DestructiveRole);
        box.setDefaultButton(useButton);
        box.setEscapeButton(useButton);
        box.exec();
        m_userDecision.storeRelease(box.clickedButton() == downloadButton ? 0 : 1);
        m_decisionSemaphore.release();
    } else if (recoveryEvent->kind == SnapshotRecoveryEvent::Finished) {
        m_success = recoveryEvent->success;
        m_cancelled = recoveryEvent->cancelled;
        QString persistentZipPath;
        if (m_success) {
            persistentZipPath = recoveryEvent->message;
            m_failureReason.clear();
            m_progressBar->setValue(100);
            m_statusLabel->setText(SRTr("Snapshot extracted. Starting node..."));
        } else if (m_cancelled) {
            m_failureReason.clear();
            m_statusLabel->setText(SRTr("Snapshot download cancelled."));
        } else {
            m_failureReason = recoveryEvent->message;
            m_statusLabel->setText(SRTr("Snapshot recovery failed: %1").arg(m_failureReason));
        }

        if (m_worker) {
            m_worker->wait();
            delete m_worker;
            m_worker = 0;
        }

        if (m_success && !persistentZipPath.isEmpty() && QFileInfo(persistentZipPath).isFile()) {
            const qint64 sizeMB = QFileInfo(persistentZipPath).size() / (1024 * 1024);
            QMessageBox::StandardButton reply = QMessageBox::question(
                this,
                SRTr("Keep snapshot?"),
                SRTr("Keep the downloaded snapshot file (%1 MB) at:\n\n%2\n\n"
                     "If kept, future recovery will reuse it after SHA256 verification "
                     "instead of downloading again.").arg(sizeMB).arg(persistentZipPath),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (reply == QMessageBox::No)
                QFile::remove(persistentZipPath);
        }

        if (!m_success && !m_cancelled) {
            const QString failZipPath = recoveryEvent->zipPath;
            if (!failZipPath.isEmpty() && QFileInfo(failZipPath).isFile()) {
                const qint64 sizeMB = QFileInfo(failZipPath).size() / (1024 * 1024);
                QMessageBox::StandardButton reply = QMessageBox::question(
                    this,
                    SRTr("Keep snapshot?"),
                    SRTr("Recovery failed, but the snapshot archive (%1 MB) passed verification.\n\n"
                         "Keep it at:\n%2\n\n"
                         "Future recovery will reuse it instead of downloading again.")
                        .arg(sizeMB).arg(failZipPath),
                    QMessageBox::Yes | QMessageBox::No,
                    QMessageBox::Yes);
                if (reply == QMessageBox::No)
                    QFile::remove(failZipPath);
            }
        }

        accept();
    }
    return true;
}
