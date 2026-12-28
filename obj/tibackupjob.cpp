/*
 *
tiBackupLib - A intelligent desktop/standalone backup system library

Copyright (C) 2014 Rene Hadler, rene@hadler.me, https://hadler.me

    This file is part of tiBackup.

    tiBackupLib is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    tiBackupLib is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with tiBackupLib.  If not, see <http://www.gnu.org/licenses/>.

*/

#include "tibackupjob.h"

#include <QDebug>
#include <QDir>
#include <QStorageInfo>
#include <QDateTime>
#include <QJsonObject>
#include <QJsonArray>
#include <QTimeZone>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryFile>
#include <QRegularExpression>
#include <QRegularExpressionMatch>
#include <QScopeGuard>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>

#include <fcntl.h>
#include <unistd.h>

#include "tibackupmailer.h"

#include "exitcodes.h"
#include "../tibackuplib.h"
#include "../ticonf.h"
#include "../pbsclient.h"
#include "../sshclient.h"
#include "config.h"
#include "workers/tibackupjobworker.h"

namespace {

// Everything the steps of one run share.
struct BackupRun
{
    explicit BackupRun(QTextStream &detailLog) : log(detailLog) {}

    QTextStream      &log;
    tiBackupResult    result = tiBackupResult::Success;
    QStringList       messages;       // general messages for the notification mail
    QStringList       pbsMessages;
    QList<tiBackupJobLog>    rsyncLogs;
    QList<tiBackupJobPBSLog> pbsLogs;

    // The result only ever gets worse.
    void raise(tiBackupResult r) { if(r > result) result = r; }

    void note(const QString &msg)
    {
        log << msg << "\n";
        log.flush();
    }
    void problem(tiBackupResult r, const QString &msg)
    {
        raise(r);
        messages.append(msg);
        note(msg);
    }
    void pbsProblem(tiBackupResult r, const QString &msg)
    {
        raise(r);
        pbsMessages.append(msg);
        note(msg);
    }
};

QString resultTag(tiBackupResult r)
{
    switch(r)
    {
    case tiBackupResult::Success: return QStringLiteral("OK");
    case tiBackupResult::Warning: return QStringLiteral("WARNING");
    case tiBackupResult::Failed:  break;
    }
    return QStringLiteral("FAILED");
}

bool hasControlChars(const QString &s)
{
    return std::any_of(s.cbegin(), s.cend(), [](QChar c) { return c.category() == QChar::Other_Control; });
}

// Names that come from a PBS server and become file names below the target directory.
bool safeFileName(const QString &s)
{
    static const QRegularExpression re(QStringLiteral("\\A[A-Za-z0-9_][A-Za-z0-9._-]*\\z"));
    return re.match(s).hasMatch();
}

// The log of one run, as shown in the web UI.
struct DetailLog
{
    explicit DetailLog(const tiBackupJob &job)
    {
        const QString now = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm");
        file.setFileName(QString("%1/%2__%3.log").arg(tiConfMain().getLogsDetailDir(), now, job.name));
        if(!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Unbuffered))
            qWarning() << "Backupjob" << job.name << ": cannot write" << file.fileName() << file.errorString();
        stream.setDevice(&file);
        stream << QString("Starting backup for %1 at %2 on %3 (%4)").arg(job.name, now, job.device, job.partition_uuid) << "\n";
        stream.flush();
    }

    QFile       file;
    QTextStream stream;
};

// Makes sure that the data has really arrived on the drive. rsync is done as soon as the
// kernel has taken the data; writing it out can take minutes more, and neither rsync nor
// umount report it if that fails, e.g. because the drive was pulled out in the meantime.
// syncfs() does (Linux 5.8 and later), but only errors since the descriptor was opened:
// create this BEFORE writing, and call finish() before unmounting, as an open descriptor
// keeps the drive busy.
class DriveSync
{
public:
    explicit DriveSync(const QString &mountDir)
        : m_fd(::open(QFile::encodeName(mountDir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)),
          m_errno(m_fd < 0 ? errno : 0) {}
    ~DriveSync() { release(); }
    DriveSync(const DriveSync &) = delete;
    DriveSync &operator=(const DriveSync &) = delete;

    void finish(BackupRun &run)
    {
        if(m_fd >= 0)
        {
            run.note(QStringLiteral("Writing buffered data to the drive"));
            if(::syncfs(m_fd) != 0)
                m_errno = errno;
        }
        release();
        if(m_errno != 0)
            run.problem(tiBackupResult::Failed,
                        QString("The data could NOT be written to the drive completely (%1). Was it detached too early?")
                            .arg(QString::fromLocal8Bit(std::strerror(m_errno))));
        m_errno = 0;
    }

    // Without writing anything: nothing more is to be saved on a drive that is gone.
    void release()
    {
        if(m_fd >= 0)
            ::close(m_fd);
        m_fd = -1;
    }

private:
    int m_fd;
    int m_errno;
};

// Run a pre/post-backup script. The script must live INSIDE the configured scripts
// directory (a job may not run an arbitrary file), and it runs UNPRIVILEGED as
// scriptUser - root only via explicit sudo inside the script.
void runUserScript(BackupRun &run, const QString &script, const QString &when,
                   const QString &scriptUser, const QString &deviceMountDir)
{
    if(script.isEmpty())
        return;

    const QString scriptPath = TiBackupLib::confineToScriptsDir(script);
    if(scriptPath.isEmpty())
    {
        run.problem(tiBackupResult::Warning,
                    QString("Script %1 Backup <%2> is outside the scripts directory or missing, skipping").arg(when, script));
        return;
    }

    run.note(QString("Script <%1> will be taken as template").arg(scriptPath));

    QFile file(scriptPath);
    if(!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        run.problem(tiBackupResult::Warning,
                    QString("Script %1 Backup <%2> could not be read: %3").arg(when, scriptPath, file.errorString()));
        return;
    }
    const QString source = TiBackupLib::convertGeneric2Path(QString::fromUtf8(file.readAll()), deviceMountDir);
    file.close();

    // Materialise the computed script in a private temp file (QTemporaryFile: atomic
    // O_EXCL, random name, 0600 - defeats the predictable-name symlink race the old
    // fixed /tmp path had). Stage it in a nested scope so the QTemporaryFile is
    // DESTROYED (its write fd fully closed) before we exec it: execve() returns ETXTBSY
    // while any write fd to the target is still open, and QTemporaryFile keeps its
    // handle for the object's lifetime (close() is not enough). setAutoRemove(false)
    // keeps the file on disk after the scope.
    QString tmpfilename;
    {
        QTemporaryFile tmpScript(QDir::tempPath() + "/tibackup-XXXXXX.sh");
        tmpScript.setAutoRemove(false);
        if(tmpScript.open())
        {
            tmpfilename = tmpScript.fileName();
            tmpScript.write(source.toUtf8());
            tmpScript.flush();
            tmpScript.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        }
    }
    if(tmpfilename.isEmpty())
    {
        run.problem(tiBackupResult::Warning, QString("Script %1 Backup could not be staged.").arg(when));
        return;
    }

    run.note(QString("Computed Script <%1> will be executed %2 backup as user '%3':").arg(tmpfilename, when, scriptUser));
    run.note(QStringLiteral("------------------------------"));
    run.note(source);
    run.note(QStringLiteral("------------------------------"));

    TiBackupLib lib;
    const int rc = lib.runScriptAsUser(tmpfilename, scriptUser, -1);
    QFile::remove(tmpfilename);

    if(rc == -1)
        run.problem(tiBackupResult::Warning,
                    QString("Script %1 Backup NOT run: run-user '%2' not found (refusing to run as root).").arg(when, scriptUser));
    else if(rc != 0)
        run.problem(tiBackupResult::Warning,
                    QString("Script %1 Backup was not executed properly (exit code %2).").arg(when).arg(rc));
    else
        run.problem(tiBackupResult::Success, QString("Script %1 Backup was executed properly.").arg(when));
}

// One rsync source -> destination leg. `transport` is empty for local sources.
void runRsync(BackupRun &run, const tiBackupJob &job, const QString &label, const QString &src,
              const QString &dest, const QStringList &transport)
{
    tiConfMain main_settings;
    TiBackupLib lib;

    tiBackupJobLog log;
    log.source = src;
    log.destination = dest;

    // Arguments go to rsync as a list, so there is no shell and no word splitting. That
    // alone does not stop a value from being read as an OPTION: hence the "--" below
    // and the path checks in the caller.
    QStringList args;
    args << "-a";

    // FAT/exFAT can't store Unix permissions/owner/group, so a plain "rsync -a"
    // exits 23 ("some files/attrs were not transferred") even though the file
    // data copied fine. Detect such destinations and drop the unsupported
    // attribute-preservation flags (--modify-window=1 absorbs FAT's 2s time
    // granularity so unchanged files aren't re-copied every run). Create the directory
    // first: the file system of a path that does not exist cannot be determined.
    QDir().mkpath(dest);
    const QByteArray fsType = QStorageInfo(dest).fileSystemType().toLower();
    if(fsType == "vfat" || fsType == "msdos" || fsType == "fat" || fsType == "exfat")
    {
        args << "--no-perms" << "--no-owner" << "--no-group" << "--modify-window=1";
        run.note(QString("Destination filesystem '%1' has no POSIX attributes; "
                         "using FAT/exFAT-safe rsync options").arg(QString::fromUtf8(fsType)));
    }

    if(job.delete_add_file_on_dest)
        args << "--delete";
    if(job.compare_via_checksum)
        args << "--checksum";
    args << transport;

    if(job.save_log)
    {
        run.note(QStringLiteral("Feature: Rsync Log will be archived"));
        const QString logdir = QString("%1/%2").arg(main_settings.getValue("paths/logs").toString(), job.name);
        QDir().mkpath(logdir);
        log.rsync_path = QString("%1/%2_%3.log").arg(logdir,
            QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"), QString::number(run.rsyncLogs.size()));
        args << QString("--log-file=%1").arg(log.rsync_path);
    }

    run.note(QString("%1: Backup %2 to %3").arg(label, src, dest));

    args << "--" << src << dest;

    QString output;
    log.ret_code = lib.runCommandwithReturnCode(QStringLiteral("rsync"), args, -1, &output);
    output = output.trimmed();
    if(log.ret_code == 0)
    {
        run.note(label + " successful.");
        if(!output.isEmpty())
            run.note(output);
    }
    else
    {
        // 24: files vanished while rsync was running. Normal on a live system.
        run.raise(log.ret_code == 24 ? tiBackupResult::Warning : tiBackupResult::Failed);
        run.note(QString("%1 failed (rsync exit code %2):").arg(label).arg(log.ret_code));
        run.note(output.isEmpty() ? QStringLiteral("(rsync produced no output)") : output);
    }
    run.rsyncLogs << log;
}

// Restore one PBS group (vm/<id> or ct/<id>) and pack it as a vzdump archive below
// destRoot. Whatever happens ends up in the returned log and in run.result.
tiBackupJobPBSLog backupPbsGroup(BackupRun &run, pbsClient &client, const PBServer &pb, const QString &storage,
                                 const QString &group, const QString &destRoot)
{
    tiBackupJobPBSLog log;
    log.vmid = group;
    log.ret_code = 0;

    TiBackupLib lib;
    const auto fail = [&](const QString &msg) {
        if(!log.errmsg.isEmpty())
            log.errmsg.append(", ");
        log.errmsg.append(msg);
        log.ret_code = 1;
        run.raise(tiBackupResult::Failed);
        run.note(msg);
    };

    const QStringList id = group.split("/");
    if(id.size() != 2 || !safeFileName(id[1]))
    {
        fail(QString("Malformed PBS backup id: %1").arg(group));
        return log;
    }
    const QString vmType = id[0];
    const QString vmID = id[1];
    // Only vm/ct are packaged below; skip anything else (e.g. host/) instead of
    // downloading files that would never be assembled.
    if(vmType != "vm" && vmType != "ct")
    {
        run.pbsProblem(tiBackupResult::Warning,
                       QString("Skipping unsupported PBS backup type '%1' for id %2").arg(vmType, group));
        log.msg = QStringLiteral("skipped, unsupported type");
        return log;
    }
    const bool isVm = vmType == "vm";

    const QString base = QString("%1/%2").arg(destRoot, vmID);
    run.note(QString("PBS Backup: Start backup for id %1 to path %2").arg(group, base));
    if(!QDir().mkpath(base))
    {
        fail(QString("Could not create %1").arg(base));
        return log;
    }

    // Do additional auth to avoid pbs ticket timeouts
    client.auth(pb.host, pb.port, pb.username, pb.password);
    const pbsClient::HttpResponse ret = client.getDatastoreSnapshots(storage, vmID, vmType);
    if(ret.status != HttpStatus::Code::OK)
    {
        fail(QString("PBS datastore listing for %1 not successful").arg(group));
        return log;
    }

    const QJsonArray snapshots = ret.data.object()["data"].toArray();
    if(snapshots.isEmpty())
    {
        run.pbsProblem(tiBackupResult::Warning, QString("VM-ID %1 has no backups, skipping").arg(group));
        log.msg = QStringLiteral("no backups on the server");
        return log;
    }

    // Get last backup
    QJsonObject snap;
    for(const QJsonValue &v : snapshots)
        if(snap.isEmpty() || v.toObject()["backup-time"].toInteger() > snap["backup-time"].toInteger())
            snap = v.toObject();

    const QDateTime dt = QDateTime::fromSecsSinceEpoch(snap["backup-time"].toInteger()).toUTC();
    const QString snapshot = QString("%1/%2").arg(group, dt.toString(Qt::ISODate));
    run.note(QString("Newest backup for %1 is from %2").arg(group, dt.toString(Qt::ISODate)));

    // Work out what to restore. The guest configuration is picked by its exact name:
    // guests with firewall rules have a second one, fw.conf.
    const QString mainConf = isVm ? QStringLiteral("qemu-server.conf") : QStringLiteral("pct.conf");
    bool haveConf = false, haveFirewall = false;
    QStringList images;
    const QJsonArray files = snap["files"].toArray();
    for(const QJsonValue &v : files)
    {
        const QString filename = v.toObject()["filename"].toString();
        // These names come from the server and become paths that we write to as root.
        if(!safeFileName(filename))
        {
            fail(QString("PBS returned an invalid file name for %1").arg(group));
            return log;
        }
        QString archive = filename.left(filename.lastIndexOf('.'));   // strip .blob/.didx/.fidx
        // Backups in "data" or "metadata" change detection mode split X.pxar into
        // X.mpxar (metadata) and X.ppxar (payload). The client restores both as X.pxar.
        if(archive.endsWith(".mpxar") || archive.endsWith(".ppxar"))
            archive = archive.chopped(6) + ".pxar";

        if(archive == mainConf)
            haveConf = true;
        else if(archive == "fw.conf")
            haveFirewall = true;
        else if(archive.endsWith(isVm ? ".img" : ".pxar"))
        {
            if(!images.contains(archive))
                images << archive;
        }
        else
            run.note(QString("File %1 not needed, skipping").arg(filename));
    }
    if(!haveConf || images.isEmpty())
    {
        fail(QString("The backup of %1 contains no %2").arg(group, haveConf ? QStringLiteral("disk image") : mainConf));
        return log;
    }

    // Create process environment for proxmox-backup-client
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("PBS_REPOSITORY", QString("%1@%2:%3").arg(pb.username, pb.host, storage));
    env.insert("PBS_PASSWORD", pb.password);
    env.insert("PBS_FINGERPRINT", pb.fingerprint);
    env.insert("PROXMOX_OUTPUT_FORMAT", "json");
    if(!pb.keypass.isEmpty())
        env.insert("PBS_ENCRYPTION_PASSWORD", pb.keypass);

    if(!pb.keyfile.isEmpty() && !QFile::exists(pb.keyfile))
    {
        fail(QString("Encryption file %1 not found!").arg(pb.keyfile));
        return log;
    }

    const auto removePath = [&run](const QString &path) {
        const QFileInfo fi(path);
        if(!fi.exists() && !fi.isSymLink())
            return;
        run.note(QString("Cleanup, remove %1").arg(path));
        if(fi.isDir() && !fi.isSymLink())
            QDir(path).removeRecursively();
        else
            QFile::remove(path);
    };

    // The restored files are only an intermediate step and as large as the guest
    // itself: remove them on every way out, not just after success.
    const QString confPath = QString("%1/%2").arg(base, mainConf);
    const QString fwPath   = QString("%1/%2").arg(base, isVm ? "qemu-server.fw" : "pct.fw");   // vzdump's names
    const auto cleanup = qScopeGuard([&] {
        removePath(confPath);
        removePath(fwPath);
        for(const QString &image : images)
            removePath(QString("%1/%2").arg(base, image));
    });

    const auto restore = [&](const QString &archive, const QString &target) {
        // proxmox-backup-client cannot overwrite files
        removePath(target);
        QStringList args = QStringList() << "restore" << snapshot << archive << target;
        if(!pb.keyfile.isEmpty())
            args << "--keyfile" << pb.keyfile;
        run.note(QString("Start PBS backup cmd: proxmox-backup-client %1").arg(args.join(" ")));

        QProcess p;
        p.setProcessEnvironment(env);
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start("proxmox-backup-client", args);
        const bool ran = p.waitForStarted(-1) && p.waitForFinished(-1);
        const QString out = ran ? QString::fromUtf8(p.readAll()).trimmed() : p.errorString();
        if(ran && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0)
        {
            run.note(QString("Successful restore of %1 %2").arg(archive, out));
            return true;
        }
        fail(QString("Restoring %1 from %2 failed: %3").arg(archive, snapshot, out));
        return false;
    };

    bool restored = restore(mainConf, confPath);
    if(restored && haveFirewall)
        restored = restore(QStringLiteral("fw.conf"), fwPath);
    for(const QString &image : images)
        if(restored)
            restored = restore(image, QString("%1/%2").arg(base, image));
    if(!restored)
        return log;

    const QString outName = isVm
        ? QString("vzdump-qemu-%1-%2.vma.zst").arg(vmID, dt.toString("yyyy_MM_dd-hh_mm_ss"))
        : QString("vzdump-lxc-%1-%2.tar.zst").arg(vmID, dt.toString("yyyy_MM_dd-hh_mm_ss"));
    const QString outPath = QString("%1/%2").arg(base, outName);

    // Remove older archives BEFORE packing the new one. This is intentional: it saves
    // the space of a second archive on the backup disk. The price is that a failure
    // below leaves none for this guest, so it must be reported.
    {
        QDir d(base);
        const QStringList old = d.entryList(QStringList() << (isVm ? "vzdump-qemu-*" : "vzdump-lxc-*"), QDir::Files);
        for(const QString &f : old)
            QFile::remove(d.filePath(f));
    }

    QString error;
    if(isVm)
    {
        run.note(QStringLiteral("Start compressing VM"));

        // Run "vma create /dev/stdout -c <conf> [-c <fw>] <dev=img>..." piped into
        // "zstd -f -3 -T4 -o <out>" without bash, via QProcess chaining. Each image is
        // one "devname=path" argv token, so paths with spaces/metacharacters stay intact.
        QStringList vmaArgs = QStringList() << "create" << "/dev/stdout" << "-c" << confPath;
        if(haveFirewall)
            vmaArgs << "-c" << fwPath;
        for(const QString &img : images)
            vmaArgs << QString("%1=%2/%3").arg(img.section('.', 0, 0), base, img);
        run.note(QString("Execute VMA-ZStd: vma %1 | zstd -f -3 -T4 -o %2").arg(vmaArgs.join(" "), outPath));

        QProcess vma;
        QProcess zstd;
        vma.setStandardOutputProcess(&zstd);
        vma.start(QStringLiteral("vma"), vmaArgs);
        zstd.start(QStringLiteral("zstd"), QStringList() << "-f" << "-3" << "-T4" << "-o" << outPath);
        const bool vmaUp  = vma.waitForStarted(-1);
        const bool zstdUp = zstd.waitForStarted(-1);
        // Without its counterpart either process could wait on the pipe forever.
        if(!vmaUp)
            zstd.kill();
        if(!zstdUp)
            vma.kill();
        vma.waitForFinished(-1);
        zstd.waitForFinished(-1);

        const auto good = [](const QProcess &p, bool up) {
            return up && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
        };
        if(!vmaUp || !zstdUp)
            error = QString("could not start %1").arg(vmaUp ? "zstd" : "vma");
        else if(!good(vma, vmaUp) || !good(zstd, zstdUp))
            error = QString("vma exit %1, zstd exit %2: %3").arg(vma.exitCode()).arg(zstd.exitCode())
                        .arg(QString::fromUtf8(vma.readAllStandardError() + zstd.readAllStandardError()).trimmed().right(500));
    }
    else
    {
        run.note(QStringLiteral("Start compressing CT"));

        const QString imgDir = QString("%1/%2").arg(base, images[0]);
        // The container's own files are not trustworthy: /etc or /etc/vzdump could be
        // a symlink that would lead our writes out of the restored tree.
        const QString vzdumpDir = imgDir + "/etc/vzdump";
        if(QFileInfo(imgDir + "/etc").isSymLink() || QFileInfo(vzdumpDir).isSymLink())
            error = QStringLiteral("/etc or /etc/vzdump in the container is a symlink");
        else
        {
            const auto place = [](const QString &from, const QString &to) {
                QFile::remove(to);
                return QFile::copy(from, to);
            };
            if(!QDir().mkpath(vzdumpDir) || !place(confPath, vzdumpDir + "/pct.conf") ||
               (haveFirewall && !place(fwPath, vzdumpDir + "/pct.fw")))
                error = QStringLiteral("could not add the container configuration");
        }

        const QString tarPath = base + "/ct.tar";
        QString out;
        if(error.isEmpty() &&
           lib.runCommandwithReturnCode(QStringLiteral("tar"),
               QStringList() << "-C" << imgDir << "-cf" << tarPath << ".", -1, &out) != 0)
            error = QString("tar: %1").arg(out.trimmed().right(500));
        if(error.isEmpty() &&
           lib.runCommandwithReturnCode(QStringLiteral("zstd"),
               QStringList() << "-f" << "-3" << "-T4" << "--rm" << tarPath << "-o" << outPath, -1, &out) != 0)
            error = QString("zstd: %1").arg(out.trimmed().right(500));
        QFile::remove(tarPath);
    }

    const qint64 size = QFileInfo(outPath).size();
    if(error.isEmpty() && size <= 1000)
        error = QStringLiteral("the archive is empty");
    if(!error.isEmpty())
    {
        // Do not leave something behind that looks like a usable backup.
        QFile::remove(outPath);
        fail(QString("Compression or packaging failed for %1 (%2)").arg(outName, error));
        return log;
    }

    log.msg = QString("Successful backup, files: %1, archive: %2 (Size: %3GB)")
                  .arg(images.join(" "), outName, QString::number(size / 1024.0 / 1024.0 / 1024.0, 'f', 2));
    run.note(log.msg);
    return log;
}

// Do PBS backup if enabled. driveOk is asked before every guest.
void runPbs(BackupRun &run, const tiBackupJob &job, const QString &deviceMountDir, const std::function<bool()> &driveOk)
{
    // Check if /dev/stdout is a symlink, needed for PBS Backups
    if(!QFileInfo("/dev/stdout").isSymLink())
    {
        run.pbsProblem(tiBackupResult::Failed,
                       "File /dev/stdout is not a symlink, system integrity error! Cannot start PBS backup!");
        return;
    }
    if(!tiBackupJob::isValidDestination(job.pbs_dest_folder))
    {
        run.pbsProblem(tiBackupResult::Failed, QString("Invalid PBS destination folder <%1>").arg(job.pbs_dest_folder));
        return;
    }

    // A copy, not a reference into the shared singleton: it is used across a long PBS
    // restore while the main (web) thread may re-read the config.
    const std::optional<PBServer> pb = tiConfPBServers::instance()->getItemByUuid(job.pbs_server_uuid);
    if(!pb)
    {
        run.pbsProblem(tiBackupResult::Failed, QString("PBS %1 not found in config").arg(job.pbs_server_uuid));
        return;
    }
    if(pb->fingerprint.isEmpty())
    {
        run.pbsProblem(tiBackupResult::Failed,
                       QString("PBS %1 (%2) has no pinned TLS fingerprint; run 'Test connection' and save it first").arg(pb->name, pb->host));
        return;
    }

    const std::unique_ptr<pbsClient> client(pbsClient::instanceUnique());
    client->setExpectedFingerprint(pb->fingerprint);
    if(client->auth(pb->host, pb->port, pb->username, pb->password) != HttpStatus::Code::OK)
    {
        const QString seen = client->capturedFingerprint();
        run.pbsProblem(tiBackupResult::Failed,
            !seen.isEmpty() && !pbsClient::fingerprintMatches(seen, pb->fingerprint)
                ? QString("PBS %1 (%2) presents a different TLS certificate than the pinned one (now %3)").arg(pb->name, pb->host, seen)
                : QString("PBS %1 (%2) auth not successful").arg(pb->name, pb->host));
        return;
    }

    const QString destRoot = TiBackupLib::convertGeneric2Path(job.pbs_dest_folder, deviceMountDir);
    for(const QString &group : job.pbs_backup_ids)
        if(driveOk())
            run.pbsLogs << backupPbsGroup(run, *client, *pb, job.pbs_server_storage, group, destRoot);
}

// We notify the recipients now about the status. `headline` tells what happened and
// whether the drive can be detached.
void sendNotification(BackupRun &run, const tiBackupJob &job, const QString &headline)
{
    if(!job.notify)
        return;
    tiConfMain main_settings;

    run.note(QString("We send notification now to %1").arg(job.notifyRecipients));

    // The tag comes first so a failure is visible in the mailbox; the rest is unchanged
    // for the sake of existing mail filters.
    const QString subject = QString("[%1] Information for backupjob <%2>").arg(resultTag(run.result), job.name);

    QString mailMsg = headline + "\n\nGenerated backup information: \n\n";
    mailMsg.append(QString("  Result: %1\n").arg(resultTag(run.result)));
    for(const auto &msg : run.messages)
        mailMsg.append(QString("  %1\n").arg(msg));

    if(job.pbs && (!run.pbsLogs.isEmpty() || !run.pbsMessages.isEmpty()))
    {
        const bool pbsok = run.pbsMessages.isEmpty() &&
            std::all_of(run.pbsLogs.cbegin(), run.pbsLogs.cend(),
                        [](const tiBackupJobPBSLog &l) { return l.errmsg.isEmpty(); });
        mailMsg.append(pbsok ? QString("  PBS-Backup is okay.\n")
                             : QString("  PBS-Backup problems occurred, see below.\n"));
        for(const auto &msg : run.pbsMessages)
            mailMsg.append(QString("  %1\n").arg(msg));

        mailMsg.append(QString("\nPBS status information: \n\n"));
        for(const auto &log : run.pbsLogs)
            mailMsg.append(log.errmsg.isEmpty() ? QString("  %1 -> %2\n").arg(log.vmid, log.msg)
                                                : QString("  %1 -> FAILED: %2\n").arg(log.vmid, log.errmsg));
    }

    // Rsync status
    if(!run.rsyncLogs.isEmpty())
        mailMsg.append(QString("\nRsync status information: \n\n"));
    QStringList mailAttachments;
    for(const auto &log : run.rsyncLogs)
    {
        mailMsg.append(QString("  %1 -> %2 :: %3\n").arg(log.source, log.destination, exitCodesRsync::getMsg(log.ret_code)));
        // Attach the per-leg rsync logs (when the job keeps them). Attachment names
        // are the real log file names; the mailer base64-encodes them.
        if(!log.rsync_path.isEmpty() && QFile::exists(log.rsync_path))
            mailAttachments << log.rsync_path;
    }

    // One transport for both notifications and the web "test mail": honours the
    // configured port + security (none/STARTTLS/SSL). Password is stored base64. An
    // empty sender falls back to the historical default inside the mailer.
    tiBackupMailer::Params mp;
    mp.server   = main_settings.getValue("smtp/server").toString();
    mp.port     = main_settings.getValue("smtp/port").toInt();   // 0 -> mailer uses 25
    mp.security = tiBackupMailer::securityFromString(main_settings.getValue("smtp/security").toString());
    mp.auth     = main_settings.getValue("smtp/auth").toBool();
    mp.username = main_settings.getValue("smtp/username").toString();
    mp.password = QString::fromUtf8(QByteArray::fromBase64(main_settings.getValue("smtp/password").toString().toLatin1()));
    mp.from     = main_settings.getValue("smtp/from").toString();

    const tiBackupMailer::Result mres =
        tiBackupMailer::send(mp, job.notifyRecipients, subject, mailMsg, mailAttachments);
    if(mres.ok)
    {
        run.note(QString("Mail message was sent successfully to %1").arg(job.notifyRecipients));
        return;
    }
    run.raise(tiBackupResult::Warning);
    run.note(QString("Mail message was NOT sent. Error occurred: %1").arg(mres.message));
    qWarning() << "Backupjob" << job.name << ": notification mail could not be sent:" << mres.message;
}

} // namespace

tiBackupJob::tiBackupJob()
{
}

bool tiBackupJob::isValidSource(const QString &path)
{
    return path.startsWith(QLatin1Char('/')) && !hasControlChars(path);
}

bool tiBackupJob::isValidRemoteSource(const QString &path)
{
    return !path.isEmpty() && !path.startsWith(QLatin1Char('-')) && !hasControlChars(path);
}

bool tiBackupJob::isValidDestination(const QString &path)
{
    QString rest = path;
    if(rest.startsWith(tibackup_config::var_partbackup_dir))
    {
        rest.remove(0, tibackup_config::var_partbackup_dir.size());
        if(rest.isEmpty())
            return true;
    }
    return rest.startsWith(QLatin1Char('/')) && !hasControlChars(rest);
}

bool tiBackupJob::isValid(QString *error) const
{
    const auto fail = [error](const QString &msg) { if(error) *error = msg; return false; };

    for(auto it = backupdirs.cbegin(); it != backupdirs.cend(); ++it)
    {
        if(!isValidSource(it.key()))
            return fail(QStringLiteral("invalid source folder (absolute path required): %1").arg(it.key()));
        if(!isValidDestination(it.value()))
            return fail(QStringLiteral("invalid destination folder (absolute path required): %1").arg(it.value()));
    }
    if(ssh)
        for(const tiBackupJobSSHTarget &t : ssh_targets)
            for(auto it = t.backupdirs.cbegin(); it != t.backupdirs.cend(); ++it)
            {
                if(!isValidRemoteSource(it.key()))
                    return fail(QStringLiteral("invalid SSH source folder: %1").arg(it.key()));
                if(!isValidDestination(it.value()))
                    return fail(QStringLiteral("invalid destination folder (absolute path required): %1").arg(it.value()));
            }
    if(pbs && !isValidDestination(pbs_dest_folder))
        return fail(QStringLiteral("invalid PBS destination folder (absolute path required)"));
    return true;
}

bool tiBackupJob::startBackup()
{
    return runBackup() != tiBackupResult::Failed;
}

bool tiBackupJob::startBackup(DeviceDiskPartition *part)
{
    return runBackup(part) != tiBackupResult::Failed;
}

tiBackupResult tiBackupJob::runBackup()
{
    return runBackup(tiBackupRunContext());
}

tiBackupResult tiBackupJob::runBackup(DeviceDiskPartition *part)
{
    return runBackup(part, tiBackupRunContext());
}

tiBackupResult tiBackupJob::runBackup(const tiBackupRunContext &context)
{
    if(partition_uuid.isEmpty())
    {
        qWarning() << QString("tiBackupJob::runBackup() -> Partition-UUID for Backupjob %1 is not set").arg(name);
        return tiBackupResult::Failed;
    }

    DeviceDiskPartition part = TiBackupLib::getPartitionByUUID(partition_uuid);
    if(part.name.isEmpty())
    {
        qWarning() << QString("tiBackupJob::runBackup() -> Disk for BackupJob %1 is not attached, aborting").arg(name);
        // Usually no mail: with rotating drives it is normal that a scheduled job finds
        // its disk detached. But if this one was waiting for its turn, the drive was there
        // and has been pulled out too early.
        if(context.waited)
        {
            DetailLog detailLog(*this);
            BackupRun run(detailLog.stream);
            run.problem(tiBackupResult::Failed, QStringLiteral("The drive was detached while this backup was waiting for its turn"));
            sendNotification(run, *this, QString("Backupjob <%1> was NOT executed: drive %2 was detached too early.").arg(name, device));
        }
        return tiBackupResult::Failed;
    }

    return runBackup(&part, context);
}

void tiBackupJob::startBackupThread(backupManager *manager)
{
    startBackupThread(manager, tiBackupRunContext());
}

void tiBackupJob::startBackupThread(backupManager *manager, const tiBackupRunContext &context)
{
    QThread* thread = new QThread;
    tiBackupJobWorker* worker = new tiBackupJobWorker();
    worker->setJobName(name);
    worker->setContext(context);
    worker->moveToThread(thread);
    QObject::connect(thread, &QThread::started, worker, &tiBackupJobWorker::process);
    // Carry the backup outcome to the manager so it can record it. manager lives on the
    // main thread (context object) -> queued.
    QObject::connect(worker, &tiBackupJobWorker::finishedWithResult, manager,
                     [manager, name = name](tiBackupResult result) { manager->onBackupResult(name, result); });
    QObject::connect(worker, &tiBackupJobWorker::finished, thread, &QThread::quit);
    QObject::connect(worker, &tiBackupJobWorker::finished, worker, &QObject::deleteLater);
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

tiBackupResult tiBackupJob::runBackup(DeviceDiskPartition *part, const tiBackupRunContext &context)
{
    TiBackupLib lib;
    tiConfMain main_settings;

    // Unprivileged user that pre/post scripts run as (root-only main.conf setting;
    // never web-settable). Falls back to the compiled-in default when unset.
    QString scriptUser = main_settings.getValue("scripts/run_user").toString();
    if(scriptUser.isEmpty())
        scriptUser = QString(tibackup_config::script_run_user);

    DetailLog detailLog(*this);
    BackupRun run(detailLog.stream);
    if(context.waited)
        run.note(QStringLiteral("Another backup was using the drive, this one had to wait for its turn"));

    if(delete_add_file_on_dest)
        run.note(QStringLiteral("Feature: Additional files will be deleted"));
    if(compare_via_checksum)
        run.note(QStringLiteral("Feature: Checksum comparison enabled"));

    const bool wasMounted = lib.isMounted(part);
    if(!wasMounted)
        lib.mountPartition(part, this);
    // Ask the system instead of relying on mountPartition()'s return value: somebody else
    // (e.g. the desktop) may have mounted the drive at the same moment, so ours failed
    // although it is mounted. An empty directory must never get past this point, it would
    // turn "%MNTBACKUPDIR%/x" into "/x" on the system disk.
    QString deviceMountDir = lib.getMountDir(part);
    if(deviceMountDir.isEmpty())
    {
        run.problem(tiBackupResult::Failed, QStringLiteral("Device could not be mounted or unlocked, aborting"));
        qWarning() << "Backupjob" << name << ": device could not be mounted or unlocked";
        sendNotification(run, *this, QString("Backupjob <%1> was NOT executed: drive %2 could not be mounted or unlocked.").arg(name, device));
        return run.result;
    }
    run.note(QString(wasMounted ? "Device is already mounted on %1" : "Device was not mounted, mounting on %1").arg(deviceMountDir));

    runUserScript(run, scriptBeforeBackup, QStringLiteral("before"), scriptUser, deviceMountDir);

    // The script may have taken long, or have mounted the drive somewhere else itself.
    if(!lib.isMountedAt(part, deviceMountDir))
        deviceMountDir = lib.getMountDir(part);

    // Below the mount point of a drive that is gone lies the system disk. So never write
    // there without checking: the drive may be pulled out or unmounted at any time. (An
    // ordinary umount fails as long as driveSync holds the drive, a lazy one does not.)
    DriveSync driveSync(deviceMountDir);
    bool driveLost = false;
    const std::function<bool()> driveOk = [&] {
        if(!driveLost && (deviceMountDir.isEmpty() || !lib.isMountedAt(part, deviceMountDir)))
        {
            driveLost = true;
            run.problem(tiBackupResult::Failed,
                        QStringLiteral("The drive was unmounted or detached during the backup, skipping the remaining steps"));
        }
        return !driveLost;
    };
    driveOk();

    // We get now the folders to backup
    for(auto it = backupdirs.cbegin(); it != backupdirs.cend(); ++it)
    {
        if(!isValidSource(it.key()) || !isValidDestination(it.value()))
        {
            run.problem(tiBackupResult::Failed, QString("Invalid folder pair <%1> -> <%2>, skipping").arg(it.key(), it.value()));
            continue;
        }
        if(driveOk())
            runRsync(run, *this, QStringLiteral("RSYNC Backup"), it.key(),
                     TiBackupLib::convertGeneric2Path(it.value(), deviceMountDir), QStringList());
    }

    // Do SSH source backups if enabled (rsync pull from remote Linux servers).
    if(ssh)
    {
        for(const tiBackupJobSSHTarget &target : ssh_targets)
        {
            // A copy, not a reference into the shared singleton: it is used across the
            // whole (potentially hours-long) transfer, and the main (web) thread may
            // re-read the config meanwhile.
            const std::optional<SSHServer> srv = tiConfSSHServers::instance()->getItemByUuid(target.server_uuid);
            QString err;
            if(!srv)
            {
                run.problem(tiBackupResult::Failed, QString("SSH server %1 not found in config").arg(target.server_uuid));
                continue;
            }
            if(!srv->isValid(&err))
            {
                run.problem(tiBackupResult::Failed, QString("SSH server %1: %2").arg(srv->name, err));
                continue;
            }
            if(srv->hostkey.isEmpty())
            {
                run.problem(tiBackupResult::Failed,
                            QString("SSH server %1 (%2) has no pinned host key; run 'Test connection' first").arg(srv->name, srv->host));
                continue;
            }

            // Pin this server's host key in a private temp known_hosts that stays
            // alive for the duration of its transfers (StrictHostKeyChecking=yes).
            QTemporaryFile knownHosts(QDir::tempPath() + "/tibackup-kh-XXXXXX");
            if(!knownHosts.open())
            {
                run.problem(tiBackupResult::Failed, QStringLiteral("Could not stage temporary known_hosts for SSH backup."));
                continue;
            }
            knownHosts.write(srv->hostkey.toUtf8());
            knownHosts.flush();

            // --protect-args: keep the remote path away from the remote shell (no
            // word-splitting/globbing). -e: the pinned ssh transport.
            const QStringList transport = QStringList()
                << "--protect-args" << "-e" << sshClient::rshCommand(*srv, knownHosts.fileName());

            for(auto it = target.backupdirs.cbegin(); it != target.backupdirs.cend(); ++it)
            {
                if(!isValidRemoteSource(it.key()) || !isValidDestination(it.value()))
                {
                    run.problem(tiBackupResult::Failed, QString("Invalid folder pair <%1> -> <%2>, skipping").arg(it.key(), it.value()));
                    continue;
                }
                if(driveOk())
                    runRsync(run, *this, QStringLiteral("SSH RSYNC Backup"), sshClient::rsyncRemote(*srv, it.key()),
                             TiBackupLib::convertGeneric2Path(it.value(), deviceMountDir), transport);
            }
        }
    }

    if(pbs)
        runPbs(run, *this, deviceMountDir, driveOk);

    // Before the script: that may want to unmount the drive or copy from it.
    driveOk();
    if(!driveLost)
        driveSync.finish(run);
    driveSync.release();

    runUserScript(run, scriptAfterBackup, QStringLiteral("after"), scriptUser, deviceMountDir);

    // Unmount the target after a backup unless the job opts out (e.g. a
    // permanently-mounted internal disk). Default is on so a removable drive can be
    // safely detached afterwards. This unmounts even when the drive was ALREADY
    // mounted at job start (e.g. auto-mounted by the OS on insertion) - which is the
    // common case on a server and the reason a plain "we mounted it" guard would
    // wrongly leave the drive mounted.
    // Done BEFORE the notification: the mail tells the user whether the drive can be
    // detached, and only now do we know.
    const auto freeToDetach = [&] {
        const QStringList waiting = context.waitingJobs ? context.waitingJobs() : QStringList();
        return waiting.isEmpty()
            ? QString("You can now detach drive %1.").arg(device)
            : QString("Do NOT detach drive %1 yet, other backups are waiting for it: %2.").arg(device, waiting.join(", "));
    };
    QString driveState;
    if(!lib.isMounted(part))
    {
        // Gone, or a script has unmounted it. Do not leave the LUKS mapping behind, the
        // drive could not be unlocked again with it.
        if(part->type == "crypto_LUKS" && QFileInfo::exists(lib.getMountPathSrc(part)))
            lib.runCommandwithReturnCode(QStringLiteral("cryptsetup"),
                                         QStringList() << "close" << QFileInfo(lib.getMountPathSrc(part)).fileName());
        driveState = driveLost ? QString("Drive %1 was unmounted or detached during the backup.").arg(device)
                               : freeToDetach();
    }
    else if(!umount_after_backup)
    {
        run.note(QString("Note: 'unmount after backup' is disabled for this job; leaving the "
                         "target mounted on %1.").arg(deviceMountDir));
        driveState = QString("Drive %1 stays mounted.").arg(device);
    }
    else if(lib.umountPartition(part))
    {
        driveState = freeToDetach();
    }
    else
    {
        run.problem(tiBackupResult::Warning,
                    QStringLiteral("Warning: the backup target could not be unmounted (still busy?); leaving it mounted."));
        driveState = QString("Do NOT detach drive %1: it is still in use and could not be unmounted.").arg(device);
    }

    const QString what = run.result == tiBackupResult::Failed
        ? QString("Backupjob <%1> FAILED, the backup is incomplete.").arg(name)
        : QString("Backupjob <%1> was executed.").arg(name);
    sendNotification(run, *this, what + " " + driveState);

    run.note(QString("Backup job finished at %1 with result %2!")
                 .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm"), resultTag(run.result)));
    return run.result;
}

QDataStream &operator<<(QDataStream &ds, const tiBackupJob &obj)
{
    ds << obj.name << obj.device << obj.partition_uuid;

    // backupdirs is a QMultiHash: stream as count + key/value pairs to keep all values
    ds << static_cast<qint32>(obj.backupdirs.size());
    for(auto it = obj.backupdirs.cbegin(); it != obj.backupdirs.cend(); ++it)
        ds << it.key() << it.value();

    ds << obj.delete_add_file_on_dest << obj.start_backup_on_hotplug
       << obj.save_log << obj.compare_via_checksum;
    ds << obj.notify << obj.notifyRecipients;
    ds << obj.scriptBeforeBackup << obj.scriptAfterBackup;
    ds << static_cast<qint32>(obj.intervalType) << obj.intervalTime << static_cast<qint32>(obj.intervalDay);
    ds << static_cast<qint32>(obj.encLUKSType) << obj.encLUKSFilePath;
    ds << obj.pbs << obj.pbs_server_uuid << obj.pbs_server_storage;
    ds << obj.pbs_backup_ids;
    ds << obj.pbs_dest_folder;

    // SSH sources: bool + list of targets, each with a QMultiHash streamed as
    // count + key/value pairs (mirrors the backupdirs encoding above).
    ds << obj.ssh;
    ds << static_cast<qint32>(obj.ssh_targets.size());
    for(const auto &t : obj.ssh_targets)
    {
        ds << t.server_uuid;
        ds << static_cast<qint32>(t.backupdirs.size());
        for(auto it = t.backupdirs.cbegin(); it != t.backupdirs.cend(); ++it)
            ds << it.key() << it.value();
    }

    // Appended after the original format; readers guard with atEnd() for old data.
    ds << obj.umount_after_backup;

    return ds;
}

QDataStream &operator>>(QDataStream &ds, tiBackupJob &obj)
{
    ds >> obj.name >> obj.device >> obj.partition_uuid;

    obj.backupdirs.clear();
    qint32 dirCount = 0;
    ds >> dirCount;
    for(qint32 i = 0; i < dirCount; ++i)
    {
        QString key, value;
        ds >> key >> value;
        obj.backupdirs.insert(key, value);
    }

    ds >> obj.delete_add_file_on_dest >> obj.start_backup_on_hotplug
       >> obj.save_log >> obj.compare_via_checksum;
    ds >> obj.notify >> obj.notifyRecipients;
    ds >> obj.scriptBeforeBackup >> obj.scriptAfterBackup;

    qint32 intervalType = 0, intervalDay = 0;
    ds >> intervalType >> obj.intervalTime >> intervalDay;
    obj.intervalType = static_cast<tiBackupJobInterval>(intervalType);
    obj.intervalDay = intervalDay;

    qint32 encLUKSType = 0;
    ds >> encLUKSType >> obj.encLUKSFilePath;
    obj.encLUKSType = static_cast<tiBackupEncLUKS>(encLUKSType);

    ds >> obj.pbs >> obj.pbs_server_uuid >> obj.pbs_server_storage;
    ds >> obj.pbs_backup_ids;
    ds >> obj.pbs_dest_folder;

    ds >> obj.ssh;
    qint32 targetCount = 0;
    ds >> targetCount;
    obj.ssh_targets.clear();
    for(qint32 i = 0; i < targetCount; ++i)
    {
        tiBackupJobSSHTarget t;
        ds >> t.server_uuid;
        qint32 dirCount2 = 0;
        ds >> dirCount2;
        for(qint32 j = 0; j < dirCount2; ++j)
        {
            QString key, value;
            ds >> key >> value;
            t.backupdirs.insert(key, value);
        }
        obj.ssh_targets.append(t);
    }

    // Optional trailing field (see operator<<): default stays true for old streams.
    if(!ds.atEnd())
        ds >> obj.umount_after_backup;

    return ds;
}
