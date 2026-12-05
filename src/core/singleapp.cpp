/***************************************************************************
 *   Copyright (C) 2010 - 2013 by Artem 'DOOMer' Galichkin                 *
 *   doomer3d@gmail.com                                                    *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>. *
 ***************************************************************************/

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QLocalSocket>
#include <QLockFile>
#include <QRegularExpression>
#include <QStandardPaths>

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "singleapp.h"

namespace {

bool verifyUserPrivateDir(const QString &path, bool enforceMode)
{
    if (path.isEmpty())
        return false;

    const QByteArray encoded = QFile::encodeName(path);
    struct stat st;
    if (::lstat(encoded.constData(), &st) != 0)
        return false;

    if (!S_ISDIR(st.st_mode))
        return false;

    const uid_t uid = ::getuid();
    if (st.st_uid != uid)
        return false;

    const mode_t perms = st.st_mode & 0777;
    if ((perms & (S_IRWXG | S_IRWXO)) != 0 || (enforceMode && perms != S_IRWXU))
    {
        if (!enforceMode)
            return false;

        const int fd = ::open(encoded.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return false;

        struct stat fst;
        const bool ok = (::fstat(fd, &fst) == 0)
                        && S_ISDIR(fst.st_mode)
                        && (fst.st_uid == uid)
                        && (::fchmod(fd, S_IRWXU) == 0);
        ::close(fd);
        return ok;
    }

    return true;
}

QString ensurePrivateRuntimeDir()
{
    const QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (verifyUserPrivateDir(runtimeDir, false))
        return runtimeDir;

    QString tempBase = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (tempBase.isEmpty())
        tempBase = QDir::tempPath();

    const QString fallbackDir = QDir(tempBase).filePath(
        QStringLiteral("screengrab-") + QString::number(::getuid()));
    const QByteArray encodedFallback = QFile::encodeName(fallbackDir);

    if (::mkdir(encodedFallback.constData(), S_IRWXU) != 0 && errno != EEXIST)
        return QString();

    if (!verifyUserPrivateDir(fallbackDir, true))
        return QString();

    return fallbackDir;
}

bool probeLocalServer(const QString &socketPath, int timeoutMs)
{
    QLocalSocket probe;
    probe.connectToServer(socketPath, QIODevice::WriteOnly);
    if (probe.waitForConnected(timeoutMs))
    {
        probe.disconnectFromServer();
        return true;
    }
    return false;
}

} // namespace

/*!
    Creates the single application object
    \param argc Number of command line arguments
    \param argv Array of command line argwuments
    \param uniqueKey String key for unique shared data identifier
 */
SingleApp::SingleApp(int& argc, char* argv[], const QString &keyString) : QApplication(argc, argv), uniqueKey(keyString)
{
    running = false;
    localServer = nullptr;
}

SingleApp::~SingleApp()
{
    if (localServer != nullptr)
        localServer->close();
}

/*!
    Initializes the single application by probing or listening on a user-private local socket
 */
void SingleApp::init()
{
    if (localServer != nullptr)
        return;

    const QString runtimeDir = ensurePrivateRuntimeDir();
    if (runtimeDir.isEmpty())
    {
        qWarning("Unable to locate or create a private runtime directory for single-instance IPC.");
        return;
    }

    QString safeKey = uniqueKey;
    safeKey.replace(QLatin1Char('/'), QLatin1Char('_'));
    safeKey.replace(QLatin1Char('\\'), QLatin1Char('_'));
    if (safeKey.isEmpty() || safeKey == QLatin1String(".") || safeKey == QLatin1String(".."))
        safeKey = QStringLiteral("screengrab-") + QString::number(::getuid());

    socketPath = QDir(runtimeDir).filePath(safeKey + QStringLiteral(".sock"));
    lockPath = QDir(runtimeDir).filePath(safeKey + QStringLiteral(".lock"));

    if (probeLocalServer(socketPath, timeout))
    {
        running = true;
        return;
    }

    QLockFile lockFile(lockPath);
    lockFile.setStaleLockTime(5000);
    if (!lockFile.tryLock(timeout))
    {
        if (probeLocalServer(socketPath, timeout))
        {
            running = true;
            return;
        }
        qWarning("Unable to acquire single-instance lock: %s", qPrintable(lockPath));
        return;
    }

    if (probeLocalServer(socketPath, timeout))
    {
        running = true;
        return;
    }

    running = false;
    QLocalServer::removeServer(socketPath);

    // Create local server with user-only permissions before listening.
    localServer = new QLocalServer(this);
    localServer->setSocketOptions(QLocalServer::UserAccessOption);
    connect(localServer, &QLocalServer::newConnection, this, &SingleApp::receiveMessage);
    if (!localServer->listen(socketPath))
    {
        qWarning("Unable to create single instance server: %s", qPrintable(localServer->errorString()));
        localServer->deleteLater();
        localServer = nullptr;
        return;
    }
}

// public slots.

void SingleApp::receiveMessage()
{
    if (localServer == nullptr)
        return;

    QLocalSocket *localSocket = localServer->nextPendingConnection();
    if (!localSocket)
        return;

    if (localSocket->bytesAvailable() == 0 && !localSocket->waitForReadyRead(timeout))
    {
        qDebug("%s", qPrintable(localSocket->errorString()));
        localSocket->disconnectFromServer();
        localSocket->deleteLater();
        return;
    }

    constexpr qint64 kMaxIpcMessageBytes = 256;
    if (localSocket->bytesAvailable() > kMaxIpcMessageBytes)
    {
        localSocket->disconnectFromServer();
        localSocket->deleteLater();
        return;
    }

    const QByteArray byteArray = localSocket->read(kMaxIpcMessageBytes + 1);
    if (byteArray.size() > kMaxIpcMessageBytes || byteArray.contains('\0'))
    {
        localSocket->disconnectFromServer();
        localSocket->deleteLater();
        return;
    }

    const QString message = QString::fromUtf8(byteArray).trimmed();
    static const QRegularExpression validMsgRe(QStringLiteral("\\Ascreengrab --type=[0-3]\\z"));
    if (validMsgRe.match(message).hasMatch())
    {
        emit messageReceived(message);
    }

    localSocket->disconnectFromServer();
    localSocket->deleteLater();
}

// public functions.

/*!
    Checks if the instance is running
    \return bool Return tue if running
 */
bool SingleApp::isRunning()
{
    return running;
}

/*1
    Sends message to another running instance of application
    \param message String sent message
    \tryitn bool Return status of sending process
 */
bool SingleApp::sendMessage(const QString &message)
{
    if (!running || socketPath.isEmpty())
        return false;
    QLocalSocket localSocket(this);
    localSocket.connectToServer(socketPath, QIODevice::WriteOnly);
    if (!localSocket.waitForConnected(timeout))
    {
        qDebug("%s",qPrintable(localSocket.errorString()));
        return false;
    }
    localSocket.write(message.toUtf8());
    if (!localSocket.waitForBytesWritten(timeout))
    {
        qDebug("%s",qPrintable(localSocket.errorString()));
        return false;
    }
    localSocket.disconnectFromServer();
    return true;
}
