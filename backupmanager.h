#ifndef BACKUPMANAGER_H
#define BACKUPMANAGER_H

#include <QObject>
#include <QHash>
#include <memory>

#include "ticonf.h"

class tiConfBackupJobs;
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
        warning     // finished, but needs attention
    };

    bool startBackup(const QString &name);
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

};

#endif // BACKUPMANAGER_H
