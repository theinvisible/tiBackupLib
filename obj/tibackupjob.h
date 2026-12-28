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

#ifndef TIBACKUPJOB_H
#define TIBACKUPJOB_H

#include <QString>
#include <QHash>
#include <QMultiHash>
#include <QDataStream>
#include <QStringList>

#include <functional>

#include "devicedisk.h"
#include "backupmanager.h"

class backupManager;

enum class tiBackupJobInterval {
    NONE,
    DAILY,
    WEEKLY,
    MONTHLY
};

enum class tiBackupEncLUKS {
    NONE,
    FILE,
    GENUSBDEV
};

// Outcome of a run, ordered by severity.
enum class tiBackupResult {
    Success,
    Warning,    // all data is backed up, but something else needs attention: a script
                // failed, the drive could not be unmounted, files vanished during the
                // run, a guest has no backups, the mail could not be sent
    Failed      // the backup did not run or is incomplete
};

// What a run needs to know about its surroundings (see BackupQueue).
struct tiBackupRunContext
{
    // Names of the jobs that are waiting for the same drive; called from the backup thread.
    std::function<QStringList()> waitingJobs;
    // This job had to wait, so its drive was attached when it was requested.
    bool waited = false;
};

class tiBackupJobLog
{
public:
    QString rsync_path;
    QString source;
    QString destination;
    int ret_code;
};

class tiBackupJobPBSLog
{
public:
    QString vmid;
    QString msg;
    QString errmsg;
    int ret_code;
};

// One SSH source server referenced by a job, together with its remote-source ->
// local-destination folder mappings (dest may contain the %MNTBACKUPDIR% token).
class tiBackupJobSSHTarget
{
public:
    QString server_uuid;
    QMultiHash<QString, QString> backupdirs;
};

class tiBackupJob
{
public:
    tiBackupJob();

    QString name;
    QString device;
    QString partition_uuid;

    QMultiHash<QString, QString> backupdirs;

    bool delete_add_file_on_dest;
    bool start_backup_on_hotplug;
    bool save_log;
    bool compare_via_checksum;
    // Unmount the backup target after a successful run (default on). Off leaves a
    // permanently-mounted internal target disk mounted. Unmounts even when the
    // drive was already mounted at job start (e.g. auto-mounted by the OS).
    bool umount_after_backup = true;

    bool notify;
    QString notifyRecipients;

    QString scriptBeforeBackup;
    QString scriptAfterBackup;

    tiBackupJobInterval intervalType;
    QString intervalTime;
    int intervalDay;

    tiBackupEncLUKS encLUKSType;
    QString encLUKSFilePath;

    bool pbs;
    QString pbs_server_uuid;
    QString pbs_server_storage;
    QList<QString> pbs_backup_ids;
    QString pbs_dest_folder;

    bool ssh;
    QList<tiBackupJobSSHTarget> ssh_targets;

    // Run the backup and report how it went.
    tiBackupResult runBackup();
    tiBackupResult runBackup(DeviceDiskPartition *part);
    tiBackupResult runBackup(const tiBackupRunContext &context);
    tiBackupResult runBackup(DeviceDiskPartition *part, const tiBackupRunContext &context);

    // Same, false only for tiBackupResult::Failed.
    bool startBackup();
    void startBackupThread(backupManager *manager);
    void startBackupThread(backupManager *manager, const tiBackupRunContext &context);
    bool startBackup(DeviceDiskPartition *part);

    // Folder checks, applied when a job is saved and again when it runs. rsync must not
    // mistake a path for an option or for a remote "host:path", so local paths have to
    // be absolute; a destination may start with %MNTBACKUPDIR% instead.
    static bool isValidSource(const QString &path);
    static bool isValidRemoteSource(const QString &path);
    static bool isValidDestination(const QString &path);
    bool isValid(QString *error = nullptr) const;
};

QDataStream &operator<<(QDataStream &ds, const tiBackupJob &obj);
QDataStream &operator>>(QDataStream &ds, tiBackupJob &obj);

#endif // TIBACKUPJOB_H
