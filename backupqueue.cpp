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

#include "backupqueue.h"

#include <algorithm>

namespace {

auto byName(const QString &name)
{
    return [name](const BackupQueue::Entry &e) { return e.name == name; };
}

} // namespace

bool BackupQueue::conflict(const Entry &a, const Entry &b)
{
    // The uuid as well: right after a drive was plugged in its disk may still be unknown.
    return a.uuid == b.uuid || (!a.disk.isEmpty() && a.disk == b.disk);
}

bool BackupQueue::add(const QString &name, const QString &uuid, const QString &disk)
{
    const QMutexLocker lock(&m_mutex);
    if(std::any_of(m_waiting.cbegin(), m_waiting.cend(), byName(name)) ||
       std::any_of(m_running.cbegin(), m_running.cend(), byName(name)))
        return false;
    m_waiting.append(Entry{ name, uuid, disk, false });
    return true;
}

std::optional<BackupQueue::Entry> BackupQueue::takeNext()
{
    const QMutexLocker lock(&m_mutex);
    for(qsizetype i = 0; i < m_waiting.size(); ++i)
    {
        const Entry e = m_waiting.at(i);
        const auto blocks = [&e](const Entry &other) { return conflict(e, other); };
        // Earlier ones in the queue have precedence, not only running ones.
        if(std::any_of(m_running.cbegin(), m_running.cend(), blocks) ||
           std::any_of(m_waiting.cbegin(), m_waiting.cbegin() + i, blocks))
            continue;
        m_waiting.removeAt(i);
        m_running.append(e);
        return e;
    }
    for(Entry &e : m_waiting)
        e.waited = true;
    return std::nullopt;
}

void BackupQueue::finished(const QString &name)
{
    const QMutexLocker lock(&m_mutex);
    m_running.removeIf(byName(name));
}

bool BackupQueue::cancel(const QString &name)
{
    const QMutexLocker lock(&m_mutex);
    return m_waiting.removeIf(byName(name)) > 0;
}

bool BackupQueue::isWaiting(const QString &name) const
{
    const QMutexLocker lock(&m_mutex);
    return std::any_of(m_waiting.cbegin(), m_waiting.cend(), byName(name));
}

bool BackupQueue::isBusy(const QString &uuid) const
{
    const QMutexLocker lock(&m_mutex);
    return std::any_of(m_running.cbegin(), m_running.cend(), [&uuid](const Entry &e) { return e.uuid == uuid; });
}

QStringList BackupQueue::waitingBehind(const QString &name) const
{
    const QMutexLocker lock(&m_mutex);
    QStringList names;
    const auto self = std::find_if(m_running.cbegin(), m_running.cend(), byName(name));
    if(self != m_running.cend())
        for(const Entry &e : m_waiting)
            if(conflict(*self, e))
                names << e.name;
    return names;
}
