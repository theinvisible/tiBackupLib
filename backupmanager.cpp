#include "backupmanager.h"

#include <QDebug>
#include <QFileInfo>

#include "backupqueue.h"
#include "tibackuplib.h"

backupManager::backupManager(QObject *parent) : QObject(parent)
{
    // Allow statusChanged() to cross thread boundaries (worker thread -> web layer).
    qRegisterMetaType<backupManager::backupStatus>("backupManager::backupStatus");

    new BackupQueue(this);
    backups = std::make_unique<QHash<QString, backupStatus>>();
    backupjobs = std::make_unique<tiConfBackupJobs>();
    backupjobs->readBackupJobs();
}

backupManager::~backupManager()
{
    // Todo: Check if there are running backups and stop them
}

BackupQueue *backupManager::queue() const
{
    return findChild<BackupQueue *>(QString(), Qt::FindDirectChildrenOnly);
}

bool backupManager::startBackup(const QString &name)
{
    return startBackup(name, QString());
}

bool backupManager::startBackup(const QString &name, const QString &disk)
{
    // getJobByName re-reads internally and returns a value copy.
    const std::optional<tiBackupJob> job = backupjobs->getJobByName(name);
    if(!job) {
        qWarning() << "backupManager::startBackup() -> Backupjob " << name << " not found";
        return false;
    }

    const QString diskName = disk.isEmpty() ? TiBackupLib::diskOfPartition(job->partition_uuid)
                                            : QFileInfo(disk).fileName();
    if(!queue()->add(name, job->partition_uuid, diskName))
    {
        qWarning() << "backupManager::startBackup() -> Backupjob " << name << " is already running or waiting, not starting backup";
        return false;
    }

    startNext();
    if(queue()->isWaiting(name))
    {
        qInfo() << "backupManager::startBackup() -> Backupjob" << name << "waits, another backup is using disk" << diskName;
        (*backups)[name] = backupStatus::waiting;
        emit statusChanged(name, backupStatus::waiting);
    }
    return true;
}

void backupManager::startNext()
{
    BackupQueue *q = queue();
    while(const std::optional<BackupQueue::Entry> next = q->takeNext())
    {
        const QString name = next->name;
        // Read the job again, it may have been edited or deleted while it was waiting.
        std::optional<tiBackupJob> job = backupjobs->getJobByName(name);
        if(!job)
        {
            qWarning() << "backupManager::startNext() -> Backupjob" << name << "no longer exists, skipping";
            q->finished(name);
            backups->remove(name);
            emit statusChanged(name, backupStatus::standby);
            continue;
        }
        if(job->partition_uuid != next->uuid)
        {
            q->finished(name);   // has another target now, which may be in use
            q->add(name, job->partition_uuid, TiBackupLib::diskOfPartition(job->partition_uuid));
            continue;
        }

        qInfo() << "backupManager::startNext() -> Backupjob" << name << "is starting now";
        (*backups)[name] = backupStatus::running;
        emit statusChanged(name, backupStatus::running);

        tiBackupRunContext context;
        context.waited = next->waited;
        context.waitingJobs = [q, name] { return q->waitingBehind(name); };
        job->startBackupThread(this, context);
    }
}

bool backupManager::cancelWaiting(const QString &name)
{
    if(!queue()->cancel(name))
        return false;
    qInfo() << "backupManager::cancelWaiting() -> Backupjob" << name << "was taken out of the queue";
    backups->remove(name);
    emit statusChanged(name, backupStatus::standby);
    return true;
}

bool backupManager::isPartitionBusy(const QString &uuid) const
{
    return queue()->isBusy(uuid);
}

QHash<QString, backupManager::backupStatus> *backupManager::getBackupStatus()
{
    return backups.get();
}

backupManager::backupStatus backupManager::getBackupStatus(const QString &name)
{
    return (backups->contains(name)) ? (*backups)[name] : backupStatus::standby;
}

void backupManager::onBackupFinished(const QString &name, bool ok)
{
    onBackupResult(name, ok ? tiBackupResult::Success : tiBackupResult::Failed);
}

void backupManager::onBackupResult(const QString &name, tiBackupResult result)
{
    backupStatus status = backupStatus::failed;
    switch(result)
    {
    case tiBackupResult::Success: status = backupStatus::finished; break;
    case tiBackupResult::Warning: status = backupStatus::warning;  break;
    case tiBackupResult::Failed:  status = backupStatus::failed;   break;
    }
    (*backups)[name] = status;
    emit statusChanged(name, status);

    queue()->finished(name);
    startNext();
}
