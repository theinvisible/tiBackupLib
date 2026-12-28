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

#ifndef BACKUPQUEUE_H
#define BACKUPQUEUE_H

#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>

#include <optional>

// Decides which backup may run when: only one at a time per physical disk, in the order
// they were requested; different disks are independent of each other.
//
// Two jobs on the same disk must not overlap: the first one to finish unmounts the drive,
// and the other would go on writing below the empty mount point, i.e. to the system disk.
// Even on different partitions the user would be told that the drive can be detached
// while the other backup is still running.
//
// Pure bookkeeping: starts no threads and touches no disk. Used by backupManager, which
// owns it as a child object. Thread-safe, as a running backup asks for waitingBehind().
class BackupQueue : public QObject
{
    Q_OBJECT
public:
    struct Entry
    {
        QString name;           // job
        QString uuid;           // target partition
        QString disk;           // e.g. "sda"; empty if unknown (drive not attached)
        bool    waited = false; // had to wait for another job
    };

    using QObject::QObject;

    // False if the job is already waiting or running.
    bool add(const QString &name, const QString &uuid, const QString &disk);

    // The next job whose disk is free; it counts as running from now on. Call until it
    // returns nothing. Whatever is left then has to wait.
    std::optional<Entry> takeNext();

    void finished(const QString &name);
    bool cancel(const QString &name);   // only while waiting

    bool isWaiting(const QString &name) const;
    bool isBusy(const QString &uuid) const;   // a backup to this partition is running

    // Jobs waiting for the disk that the running job `name` occupies.
    QStringList waitingBehind(const QString &name) const;

private:
    static bool conflict(const Entry &a, const Entry &b);

    mutable QMutex m_mutex;
    QList<Entry>   m_waiting;
    QList<Entry>   m_running;
};

#endif // BACKUPQUEUE_H
