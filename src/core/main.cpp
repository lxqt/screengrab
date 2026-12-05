/***************************************************************************
 *   Copyright (C) 2009 - 2013 by Artem 'DOOMer' Galichkin                 *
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

#include "singleapp.h"
#include "core/core.h"
#include "ui/mainwindow.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include <QDebug>
#include <QSocketNotifier>

namespace {

int sigFd[2] = {-1, -1};

void posixQuitSignalHandler(int sig)
{
    Q_UNUSED(sig)
    const int savedErrno = errno;
    if (sigFd[0] >= 0)
    {
        const char b = 1;
        ssize_t ret;
        do {
            ret = ::write(sigFd[0], &b, sizeof(b));
        } while (ret == -1 && errno == EINTR);
    }
    errno = savedErrno;
}

bool setCloexecAndNonblock(int fd)
{
    const int fdFlags = ::fcntl(fd, F_GETFD, 0);
    if (fdFlags == -1 || ::fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC) == -1)
        return false;

    const int flFlags = ::fcntl(fd, F_GETFL, 0);
    if (flFlags == -1 || ::fcntl(fd, F_SETFL, flFlags | O_NONBLOCK) == -1)
        return false;

    return true;
}

void closeSigFds()
{
    for (int &fd : sigFd)
    {
        if (fd >= 0)
        {
            ::close(fd);
            fd = -1;
        }
    }
}

struct SigFdCleanup {
    explicit SigFdCleanup(const std::vector<int> &sigs) : sigs_(sigs) {}
    std::vector<int> sigs_;
    ~SigFdCleanup()
    {
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        ::sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        for (int sig : sigs_)
            ::sigaction(sig, &sa, nullptr);
        closeSigFds();
    }
};

} // namespace

bool handleQuitSignals(const std::vector<int>& quitSignals, QObject *parent)
{
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sigFd) != 0)
    {
        sigFd[0] = -1;
        sigFd[1] = -1;
        return false;
    }

    if (!setCloexecAndNonblock(sigFd[0]) || !setCloexecAndNonblock(sigFd[1]))
    {
        closeSigFds();
        return false;
    }

    auto *notifier = new QSocketNotifier(sigFd[1], QSocketNotifier::Read, parent);
    QObject::connect(notifier, &QSocketNotifier::activated, parent, [notifier]() {
        notifier->setEnabled(false);
        char buf[64];
        while (true)
        {
            const ssize_t n = ::read(sigFd[1], buf, sizeof(buf));
            if (n > 0)
                continue;
            if (n == -1 && errno == EINTR)
                continue;
            break;
        }
        QCoreApplication::quit();
    });

    struct sigaction sa{};
    sa.sa_handler = posixQuitSignalHandler;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    for (int sig : quitSignals)
    {
        if (::sigaction(sig, &sa, nullptr) != 0)
            qWarning("Failed to install signal handler for signal %d", sig);
    }

    return true;
}

int main(int argc, char *argv[])
{
    const std::vector<int> quitSignals{SIGQUIT, SIGINT, SIGTERM, SIGHUP};
    SigFdCleanup sigCleanup(quitSignals);

    SingleApp scr(argc, argv,
                  QStringLiteral("screengrab-") + QString::number(::getuid()) + QStringLiteral("-") + QStringLiteral(VERSION));
    scr.setApplicationVersion(QStringLiteral(VERSION));
    scr.setOrganizationName(QStringLiteral("lxqt"));
    scr.setOrganizationDomain(QStringLiteral("lxqt-project.org"));
    scr.setApplicationName(QStringLiteral("screengrab"));
    scr.setDesktopFileName(QStringLiteral("screengrab"));

    handleQuitSignals(quitSignals, &scr);

    Core *ScreenGrab = Core::instance();
    ScreenGrab->processCmdLineOpts(scr.arguments());

    // SingleApp should be initialized only after processing command-line options
    // and only when single-instance mode is enabled.
    const bool singleInstance = !ScreenGrab->config()->getAllowMultipleInstance();
    if (singleInstance)
    {
        scr.init();
        if (scr.isRunning())
        {
            // Send a message to the current instance and exit.
            QString type = QString::number(ScreenGrab->config()->getDefScreenshotType());
            scr.sendMessage(QStringLiteral("screengrab --type=") + type);
            return 0;
        }
    }

    // Initialize the modules as well as the window and listen to messages.
    ScreenGrab->modules()->initModules();
    ScreenGrab->initWindow();
    if (singleInstance)
        QObject::connect(&scr, &SingleApp::messageReceived, ScreenGrab, &Core::initWindow);

    return scr.exec();
}
