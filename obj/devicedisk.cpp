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

#include "devicedisk.h"

#include <memory>
#include <type_traits>
#include <utility>

#include <QDebug>
#include <QFile>

DeviceDisk::DeviceDisk()
{
    QList<DeviceDiskPartition> partitions;
}

namespace {

struct ProbeDeleter { void operator()(blkid_probe pr) const { blkid_free_probe(pr); } };
using Probe = std::unique_ptr<std::remove_pointer_t<blkid_probe>, ProbeDeleter>;

Probe openProbe(const QString &path)
{
    return Probe(blkid_new_probe_from_filename(QFile::encodeName(path).constData()));
}

// Empty if the probe has found no such value.
QString probeValue(const Probe &pr, const char *name)
{
    const char *value = nullptr;
    blkid_probe_lookup_value(pr.get(), name, &value, nullptr);
    return QString::fromUtf8(value);
}

// The kernel's naming rule: /dev/sda -> /dev/sda1, but /dev/nvme0n1 -> /dev/nvme0n1p1.
// Do not try both: partition 1 of loop1 would be taken for the disk loop11.
QString partitionDevice(const QString &disk, int number)
{
    const QChar last = disk.back();
    const bool digit = last >= QLatin1Char('0') && last <= QLatin1Char('9');
    return disk + (digit ? QStringLiteral("p") : QString()) + QString::number(number);
}

} // namespace

void DeviceDisk::readPartitions()
{
    partitions.clear();

    if(devname.isEmpty())
        return;

    qDebug() << "DeviceDisk::readPartitions(): probe disk for partitions :: " << devname;

    // Take the numbers from the partition table instead of counting up from 1: there may
    // be gaps, and logical partitions of an MBR disk always start at 5.
    QList<int> numbers;
    {
        const Probe pr = openProbe(devname);
        const blkid_partlist table = pr ? blkid_probe_get_partitions(pr.get()) : nullptr;   // owned by pr
        if(!table)
        {
            qDebug() << "DeviceDisk::readPartitions(): cannot read the partition table, skipping scan :: " << devname;
            return;
        }
        const int count = blkid_partlist_numof_partitions(table);
        for(int i = 0; i < count; ++i)
        {
            const blkid_partition p = blkid_partlist_get_partition(table, i);
            // An extended partition is only the container of the logical ones.
            if(p && !blkid_partition_is_extended(p))
                numbers << blkid_partition_get_partno(p);
        }
    }

    for(const int number : std::as_const(numbers))
    {
        const QString device = partitionDevice(devname, number);
        const Probe pr = openProbe(device);
        if(!pr)
        {
            qDebug() << "DeviceDisk::readPartitions(): partition is in the table, but cannot be opened :: " << device;
            continue;
        }
        blkid_do_probe(pr.get());

        DeviceDiskPartition part;
        part.name  = device;
        part.uuid  = probeValue(pr, "UUID");
        part.label = probeValue(pr, "LABEL");
        part.type  = probeValue(pr, "TYPE");
        partitions.append(part);
    }
}

DeviceDiskPartition DeviceDisk::getPartitionByUUID(const QString &uuid)
{
    readPartitions();

    DeviceDiskPartition part;

    for (int i=0; i < partitions.count(); i++)
    {
        part = partitions.at(i);
        if(part.uuid == uuid)
            return part;
    }

    DeviceDiskPartition part_empty;
    return part_empty;
}

QDataStream &operator<<(QDataStream &ds, const DeviceDiskPartition &obj)
{
    ds << obj.name;
    ds << obj.uuid;
    ds << obj.label;
    ds << obj.type;

    return ds;
}

QDataStream &operator>>(QDataStream &ds, DeviceDiskPartition &obj)
{
    ds >> obj.name;
    ds >> obj.uuid;
    ds >> obj.label;
    ds >> obj.type;

    return ds;
}
