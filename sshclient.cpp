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

#include "sshclient.h"

#include <QTemporaryFile>
#include <QTextStream>
#include <QDir>
#include <QHash>
#include <QRegularExpression>

#include "tibackuplib.h"

QString sshClient::shellQuote(const QString &s)
{
    QString r = s;
    r.replace("'", "'\\''");
    return QString("'%1'").arg(r);
}

QStringList sshClient::sshOptions(const SSHServer &srv, const QString &knownHostsPath)
{
    QStringList a;
    a << "-p" << QString::number(srv.port);
    a << "-o" << "BatchMode=yes";
    a << "-o" << "ConnectTimeout=10";
    // Bound a stalled/dead connection: the backup rsync runs with no wall-clock
    // timeout (it must tolerate arbitrarily slow but live links), so without
    // keepalives a frozen connection would hang the job forever. Abort after
    // ~ServerAliveInterval*ServerAliveCountMax seconds of silence instead.
    a << "-o" << "ServerAliveInterval=15";
    a << "-o" << "ServerAliveCountMax=4";
    a << "-o" << "StrictHostKeyChecking=yes";
    if(!knownHostsPath.isEmpty())
        a << "-o" << QString("UserKnownHostsFile=%1").arg(knownHostsPath);
    // Public key only: never fall back to password/keyboard-interactive.
    a << "-o" << "PreferredAuthentications=publickey";
    a << "-o" << "PasswordAuthentication=no";
    if(!srv.keyfile.isEmpty())
        a << "-i" << srv.keyfile;
    return a;
}

QStringList sshClient::sshArgv(const SSHServer &srv, const QString &knownHostsPath)
{
    return sshOptions(srv, knownHostsPath);
}

QString sshClient::rshCommand(const SSHServer &srv, const QString &knownHostsPath)
{
    // rsync splits the -e string on spaces but honours single quotes, with a doubled
    // quote standing for a literal one (see "-e" in rsync(1)).
    QString cmd = QStringLiteral("ssh");
    for(QString a : sshOptions(srv, knownHostsPath))
        cmd += QStringLiteral(" '%1'").arg(a.replace(QLatin1Char('\''), QStringLiteral("''")));
    return cmd;
}

bool sshClient::scanHostKey(const QString &host, uint port, QString *hostkey, QString *fingerprint)
{
    TiBackupLib lib;

    // Collect the remote host key(s). ssh-keyscan writes key lines to stdout and
    // progress/comment lines (prefixed with '#') to stderr; the runner merges the
    // two, so filter '#' and blank lines to keep only the known_hosts entries.
    QString scanOut;
    QStringList scanArgs;
    // One connection per type. Name the usual ones to keep their number down: an OpenSSH
    // server (9.8 and later) locks out clients that keep connecting without logging in.
    scanArgs << "-t" << "ed25519,ecdsa,rsa" << "-T" << "10" << "-p" << QString::number(port) << "--" << host;
    lib.runCommandwithReturnCode(QStringLiteral("ssh-keyscan"), scanArgs, 20000, &scanOut);

    QStringList keyLines;
    for(const QString &line : scanOut.split('\n'))
    {
        const QString t = line.trimmed();
        if(t.isEmpty() || t.startsWith('#'))
            continue;
        keyLines << t;
    }

    if(keyLines.isEmpty())
        return false;

    const QString keys = keyLines.join("\n") + "\n";
    if(hostkey)
        *hostkey = keys;

    if(fingerprint)
        *fingerprint = keyFingerprint(keys);

    return true;
}

QString sshClient::keyFingerprint(const QString &hostkey)
{
    QTemporaryFile kf(QDir::tempPath() + "/tibackup-hk-XXXXXX");
    if(hostkey.isEmpty() || !kf.open())
        return QString();
    kf.write(hostkey.toUtf8());
    kf.flush();

    TiBackupLib lib;
    QString out;
    const int rc = lib.runCommandwithReturnCode(QStringLiteral("ssh-keygen"),
                                                QStringList() << "-l" << "-f" << kf.fileName(), 10000, &out);
    return rc == 0 ? out.trimmed() : QString();
}

namespace {

// known_hosts lines -> key type => key
QHash<QString, QString> parseHostKeys(const QString &hostkey)
{
    QHash<QString, QString> keys;
    for(const QString &line : hostkey.split('\n'))
    {
        const QStringList f = line.simplified().split(QLatin1Char(' '));
        if(f.size() >= 3 && !f.at(0).startsWith(QLatin1Char('#')))
            keys.insert(f.at(1), f.at(2));
    }
    return keys;
}

} // namespace

bool sshClient::hostKeysMatch(const QString &pinned, const QString &scanned)
{
    const QHash<QString, QString> a = parseHostKeys(pinned);
    const QHash<QString, QString> b = parseHostKeys(scanned);
    bool common = false;
    for(auto it = a.cbegin(); it != a.cend(); ++it)
    {
        const auto other = b.constFind(it.key());
        if(other == b.cend())
            continue;
        if(other.value() != it.value())
            return false;
        common = true;
    }
    return common;
}

bool sshClient::validHostKey(const QString &hostkey)
{
    // No @markers: "@cert-authority" would turn a pinned key into a trusted CA.
    static const QRegularExpression re(
        QStringLiteral("\\A[^\\s@#]\\S* [a-z0-9@.-]+ [A-Za-z0-9+/]+={0,2}\\z"));
    bool any = false;
    for(const QString &line : hostkey.split('\n'))
    {
        if(line.trimmed().isEmpty())
            continue;
        if(!re.match(line.trimmed()).hasMatch())
            return false;
        any = true;
    }
    return any;
}

QString sshClient::rsyncRemote(const SSHServer &srv, const QString &path)
{
    const QString host = srv.host.contains(QLatin1Char(':')) ? QStringLiteral("[%1]").arg(srv.host) : srv.host;
    return srv.username + QLatin1Char('@') + host + QLatin1Char(':') + path;
}

sshClient::TestResult sshClient::test(const SSHServer &srv)
{
    TestResult res;

    if(!srv.isValid(&res.message))
        return res;

    // With a pinned key simply try to log in: ssh itself refuses to go on if the host
    // presents a different one. Only if that fails find out what the host presents.
    // Scanning first every time would count as abuse (see scanHostKey()).
    if(!srv.hostkey.isEmpty())
    {
        QTemporaryFile kh(QDir::tempPath() + "/tibackup-kh-XXXXXX");
        if(!kh.open())
        {
            res.message = QStringLiteral("Could not create temporary known_hosts file.");
            return res;
        }
        kh.write(srv.hostkey.toUtf8());
        kh.flush();

        TiBackupLib lib;
        QStringList args = sshArgv(srv, kh.fileName());
        args << "--" << QString("%1@%2").arg(srv.username, srv.host);
        args << QStringLiteral("true");

        QString out;
        if(lib.runCommandwithReturnCode(QStringLiteral("ssh"), args, 20000, &out) == 0)
        {
            res.ok = true;
            res.hostkey = srv.hostkey;
            res.fingerprint = keyFingerprint(srv.hostkey);
            return res;
        }
        res.message = out.trimmed().isEmpty() ? QStringLiteral("SSH connection/auth failed.") : out.trimmed();
    }

    if(!scanHostKey(srv.host, srv.port, &res.hostkey, &res.fingerprint))
    {
        if(res.message.isEmpty())
            res.message = QStringLiteral("Host key scan failed (host unreachable or SSH not responding).");
        return res;
    }

    // Never log in to a server whose identity nobody has confirmed: whoever answers
    // could accept any key and be pinned as the genuine server.
    if(srv.hostkey.isEmpty())
        res.message = QStringLiteral("The host key is not confirmed yet.");
    else if(!hostKeysMatch(srv.hostkey, res.hostkey))
        res.message = QStringLiteral("The host key has CHANGED since it was pinned.");
    return res;
}

sshClient::ListResult sshClient::listDir(const SSHServer &srv, const QString &path)
{
    ListResult res;

    if(!srv.isValid(&res.message))
        return res;

    if(srv.hostkey.isEmpty())
    {
        res.ok = false;
        res.message = QStringLiteral("No pinned host key; run 'Test connection' first.");
        return res;
    }

    QTemporaryFile kh(QDir::tempPath() + "/tibackup-kh-XXXXXX");
    if(!kh.open())
    {
        res.ok = false;
        res.message = QStringLiteral("Could not create temporary known_hosts file.");
        return res;
    }
    kh.write(srv.hostkey.toUtf8());
    kh.flush();

    const QString target = path.isEmpty() ? QStringLiteral("/") : path;

    TiBackupLib lib;
    QStringList args = sshArgv(srv, kh.fileName());
    args << "--" << QString("%1@%2").arg(srv.username, srv.host);
    // Single argv element => ssh forwards it verbatim to the remote shell. The
    // path is shell-quoted so spaces/metacharacters can't be re-split or injected.
    // `ls -1Ap` lists one entry per line with a trailing '/' on directories.
    args << QString("ls -1Ap -- %1").arg(shellQuote(target));

    QString out;
    const int rc = lib.runCommandwithReturnCode(QStringLiteral("ssh"), args, 20000, &out);
    if(rc != 0)
    {
        res.ok = false;
        res.message = out.trimmed().isEmpty()
            ? QStringLiteral("Remote listing failed.")
            : out.trimmed();
        return res;
    }

    for(const QString &line : out.split('\n'))
    {
        const QString name = line;
        if(name.isEmpty())
            continue;
        DirEntry e;
        if(name.endsWith('/'))
        {
            e.isDir = true;
            e.name = name.left(name.length() - 1);
        }
        else
        {
            e.isDir = false;
            e.name = name;
        }
        if(e.name.isEmpty())
            continue;
        res.entries << e;
    }

    res.ok = true;
    return res;
}

sshClient::MkdirResult sshClient::mkdir(const SSHServer &srv, const QString &path)
{
    MkdirResult res;

    if(!srv.isValid(&res.message))
        return res;

    if(srv.hostkey.isEmpty())
    {
        res.ok = false;
        res.message = QStringLiteral("No pinned host key; run 'Test connection' first.");
        return res;
    }

    if(path.isEmpty())
    {
        res.ok = false;
        res.message = QStringLiteral("Empty remote path.");
        return res;
    }

    QTemporaryFile kh(QDir::tempPath() + "/tibackup-kh-XXXXXX");
    if(!kh.open())
    {
        res.ok = false;
        res.message = QStringLiteral("Could not create temporary known_hosts file.");
        return res;
    }
    kh.write(srv.hostkey.toUtf8());
    kh.flush();

    TiBackupLib lib;
    QStringList args = sshArgv(srv, kh.fileName());
    args << "--" << QString("%1@%2").arg(srv.username, srv.host);
    // Single argv element => ssh forwards it verbatim to the remote shell. The
    // path is shell-quoted so spaces/metacharacters can't be re-split or injected.
    args << QString("mkdir -- %1").arg(shellQuote(path));

    QString out;
    const int rc = lib.runCommandwithReturnCode(QStringLiteral("ssh"), args, 20000, &out);
    if(rc != 0)
    {
        res.ok = false;
        res.message = out.trimmed().isEmpty()
            ? QStringLiteral("Remote mkdir failed.")
            : out.trimmed();
        return res;
    }

    res.ok = true;
    return res;
}
