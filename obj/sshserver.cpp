#include "sshserver.h"

#include <QRegularExpression>
#include <QUuid>

SSHServer::SSHServer()
{
    uuid = QUuid::createUuid().toString().replace("{", "").replace("}", "");

    name = "";
    host = "";
    port = 22;
    username = "";
    keyfile = "";
    keypass = "";
    hostkey = "";
}

void SSHServer::genNewUuid()
{
    uuid = QUuid::createUuid().toString().replace("{", "").replace("}", "");
}

bool SSHServer::isValid(QString *error) const
{
    // \\A..\\z instead of ^..$: the latter would let a trailing newline through.
    static const QRegularExpression reHost(QStringLiteral("\\A[A-Za-z0-9:_][A-Za-z0-9._:%-]*\\z"));
    // Includes DOMAIN\user and user@domain. ':' and '/' would confuse rsync's
    // user@host:path syntax.
    static const QRegularExpression reUser(QStringLiteral("\\A[^-\\s\\p{C}'\":/][^\\s\\p{C}'\":/]*\\z"));
    static const QRegularExpression reControl(QStringLiteral("\\p{Cc}"));

    const auto fail = [error](const QString &msg) { if(error) *error = msg; return false; };

    if(!reHost.match(host).hasMatch())
        return fail(QStringLiteral("invalid SSH host name or address"));
    if(port < 1 || port > 65535)
        return fail(QStringLiteral("invalid SSH port"));
    if(!reUser.match(username).hasMatch())
        return fail(QStringLiteral("invalid SSH user name"));
    if(!keyfile.isEmpty() && (!keyfile.startsWith(QLatin1Char('/')) || reControl.match(keyfile).hasMatch()))
        return fail(QStringLiteral("the SSH key file must be an absolute path"));
    return true;
}

QDataStream &operator<<(QDataStream &ds, const SSHServer &obj)
{
    ds << obj.uuid << obj.name << obj.host << static_cast<quint32>(obj.port)
       << obj.username << obj.keyfile << obj.keypass << obj.hostkey;

    return ds;
}

QDataStream &operator>>(QDataStream &ds, SSHServer &obj)
{
    quint32 port = 0;
    ds >> obj.uuid >> obj.name >> obj.host >> port
       >> obj.username >> obj.keyfile >> obj.keypass >> obj.hostkey;
    obj.port = port;

    return ds;
}
