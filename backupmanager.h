#ifndef BACKUPMANAGER_H
#define BACKUPMANAGER_H

#include <QObject>
#include <QHash>
#include <memory>

#include "ticonf.h"

class tiConfBackupJobs;
class BackupQueue;
enum class tiBackupResult;   // obj/tibackupjob.h (which includes this header)

class backupManager : public QObject
{
    Q_OBJECT
public:
    explicit backupManager(QObject *parent = nullptr);

    enum class backupStatus {
        running,
        failed,
        finished,
        standby,
        warning,    // finished, but needs attention
        waiting     // another backup is using the drive
    };

    // Start the job, or queue it (status "waiting") while another backup uses the same
    // disk. False if there is no such job or it is already running or waiting. `disk` is
    // the target's disk (e.g. "/dev/sda") if the caller knows it: right after a drive was
    // plugged in udev may not have announced its partitions yet.
    bool startBackup(const QString &name);
    bool startBackup(const QString &name, const QString &disk);

    // Take a waiting job out of the queue; false if it is not waiting.
    bool cancelWaiting(const QString &name);

    // A backup to this partition is running right now.
    bool isPartitionBusy(const QString &uuid) const;

    QHash<QString, backupStatus> *getBackupStatus();
    backupStatus getBackupStatus(const QString &name);

public slots:
    void onBackupFinished(const QString &name, bool ok);
    void onBackupResult(const QString &name, tiBackupResult result);

signals:
    // Emitted whenever a job's live status changes (used by the web layer to push
    // updates over WebSocket). backupStatus is registered as a metatype so this
    // works across thread boundaries (queued connections).
    void statusChanged(const QString &name, backupStatus status);

private:
    std::unique_ptr<QHash<QString, backupStatus>> backups;
    std::unique_ptr<tiConfBackupJobs> backupjobs;

    ~backupManager();

    // The queue is a child object, not a member: applications create this class
    // themselves, so its size is part of the ABI.
    BackupQueue *queue() const;
    void startNext();

};

#endif // BACKUPMANAGER_H
