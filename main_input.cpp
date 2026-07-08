#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QSocketNotifier>
#include <QTcpServer>
#include <QTcpSocket>

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <termios.h>
#include <unistd.h>
#include <functional>

class LedServer : public QObject
{
    Q_OBJECT

public:
    explicit LedServer(const QString &ledDevice,
                       const QString &keyDevice,
                       const QString &serialDevice,
                       const QString &logFile,
                       quint16 port,
                       QObject *parent = nullptr)
        : QObject(parent),
          ledDevicePath(ledDevice),
          keyDevicePath(keyDevice),
          serialDevicePath(serialDevice),
          logFilePath(logFile),
          listenPort(port)
    {
    }

    ~LedServer() override
    {
        if (serialNotifier) {
            serialNotifier->setEnabled(false);
        }
        if (inputNotifier) {
            inputNotifier->setEnabled(false);
        }
        if (serialFd >= 0) {
            ::close(serialFd);
            serialFd = -1;
        }
        if (inputFd >= 0) {
            ::close(inputFd);
            inputFd = -1;
        }
        if (ledFd >= 0) {
            ::close(ledFd);
        }
    }

    bool start()
    {
        openLogFile();
        logEvent(QString("input server starting led=%1 key=%2 uart=%3 port=%4")
                     .arg(ledDevicePath)
                     .arg(keyDevicePath.isEmpty() ? "disabled" : keyDevicePath)
                     .arg(serialDevicePath.isEmpty() ? "disabled" : serialDevicePath)
                     .arg(listenPort));

        ledFd = ::open(ledDevicePath.toLocal8Bit().constData(), O_RDWR);
        if (ledFd < 0) {
            qWarning() << "open led device failed:" << ledDevicePath << strerror(errno);
            logEvent(QString("error open led device path=%1 errno=%2")
                         .arg(ledDevicePath, QString::fromLocal8Bit(strerror(errno))));
            return false;
        }

        setLed(false);

        if (!keyDevicePath.isEmpty()) {
            if (!openInputDevice()) {
                qWarning() << "open input key device failed:" << keyDevicePath;
            }
        }

        if (!serialDevicePath.isEmpty()) {
            if (!openSerialDevice()) {
                qWarning() << "open serial device failed:" << serialDevicePath;
            }
        }

        connect(&server, &QTcpServer::newConnection, this, &LedServer::onNewConnection);

        if (!server.listen(QHostAddress::Any, listenPort)) {
            qWarning() << "listen failed:" << server.errorString();
            logEvent(QString("error listen port=%1 msg=%2").arg(listenPort).arg(server.errorString()));
            return false;
        }

        qInfo() << "qt tcp input-led server listen on port" << listenPort;
        qInfo() << "key input device:" << (keyDevicePath.isEmpty() ? "disabled" : keyDevicePath);
        qInfo() << "serial device:" << (serialDevicePath.isEmpty() ? "disabled" : serialDevicePath);
        qInfo() << "log file:" << (logFilePath.isEmpty() ? "disabled" : logFilePath);
        logEvent("input server started");
        return true;
    }

private slots:
    void onNewConnection()
    {
        while (server.hasPendingConnections()) {
            QTcpSocket *socket = server.nextPendingConnection();
            qInfo() << "client connected:" << socket->peerAddress().toString() << socket->peerPort();
            logEvent(QString("tcp connected peer=%1:%2")
                         .arg(socket->peerAddress().toString())
                         .arg(socket->peerPort()));

            socket->write("Qt input LED server ready\r\n");
            socket->write(helpText());

            connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                while (socket->canReadLine()) {
                    const QByteArray line = socket->readLine().trimmed().toLower();
                    logEvent(QString("tcp command peer=%1:%2 cmd=%3")
                                 .arg(socket->peerAddress().toString())
                                 .arg(socket->peerPort())
                                 .arg(QString::fromLocal8Bit(line)));
                    handleCommand(socket, line);
                }
            });

            connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
                logEvent(QString("tcp disconnected peer=%1:%2")
                             .arg(socket->peerAddress().toString())
                             .arg(socket->peerPort()));
                socket->deleteLater();
            });
        }
    }

    void onKeyPressed(unsigned short keyCode)
    {
        ++keyCount;
        lastKeyCode = keyCode;
        qInfo() << QString("input key pressed code=%1 count=%2").arg(keyCode).arg(keyCount);
        logEvent(QString("input key pressed code=%1 count=%2").arg(keyCode).arg(keyCount));
        setLed(!ledOn);
    }

    void onInputActivated()
    {
        if (inputFd < 0) {
            return;
        }

        while (true) {
            struct input_event ev;
            const ssize_t ret = ::read(inputFd, &ev, sizeof(ev));
            if (ret == sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    onKeyPressed(ev.code);
                }
                continue;
            }

            if (ret < 0 && errno == EINTR) {
                continue;
            }

            if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }

            if (ret == 0) {
                break;
            }

            if (ret > 0) {
                qWarning() << "partial input event read:" << ret;
                logEvent(QString("partial input event read bytes=%1").arg(ret));
                break;
            }

            qWarning() << "read input key failed:" << strerror(errno);
            logEvent(QString("error read input key errno=%1").arg(QString::fromLocal8Bit(strerror(errno))));
            break;
        }
    }

    void onSerialActivated()
    {
        if (serialFd < 0) {
            return;
        }

        char buf[128];
        while (true) {
            const ssize_t ret = ::read(serialFd, buf, sizeof(buf));
            if (ret > 0) {
                serialBuffer.append(buf, static_cast<int>(ret));
                continue;
            }

            if (ret < 0 && errno == EINTR) {
                continue;
            }

            if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }

            if (ret == 0) {
                break;
            }

            qWarning() << "read serial failed:" << strerror(errno);
            break;
        }

        int newline = -1;
        while ((newline = serialBuffer.indexOf('\n')) >= 0) {
            QByteArray line = serialBuffer.left(newline);
            serialBuffer.remove(0, newline + 1);
            line = line.trimmed().toLower();
            if (!line.isEmpty()) {
                logEvent(QString("uart command cmd=%1").arg(QString::fromLocal8Bit(line)));
                handleCommand(line, [this](const QByteArray &data) {
                    writeSerial(data);
                });
            }
        }
    }

private:
    using ReplyFn = std::function<void(const QByteArray &)>;

    void handleCommand(const QByteArray &cmd, const ReplyFn &reply)
    {
        if (cmd == "help") {
            reply(helpText());
        } else if (cmd == "on" || cmd == "led on" || cmd == "led set on") {
            reply(setLed(true) ? "OK led=on\r\n" : "ERR led write failed\r\n");
        } else if (cmd == "off" || cmd == "led off" || cmd == "led set off") {
            reply(setLed(false) ? "OK led=off\r\n" : "ERR led write failed\r\n");
        } else if (cmd == "toggle" || cmd == "led toggle" || cmd == "led set toggle") {
            reply(setLed(!ledOn) ? (ledOn ? "OK led=on\r\n" : "OK led=off\r\n") : "ERR led write failed\r\n");
        } else if (cmd == "status" || cmd == "led get") {
            reply(QString("led=%1 key_count=%2 last_key_code=%3\r\n")
                      .arg(ledOn ? "on" : "off")
                      .arg(keyCount)
                      .arg(lastKeyCode)
                      .toLocal8Bit());
        } else if (cmd == "sys" || cmd == "system" || cmd == "sys get") {
            reply(systemStatus());
        } else if (cmd == "quit") {
            reply("bye\r\n");
        } else if (!cmd.isEmpty()) {
            logEvent(QString("unknown command cmd=%1").arg(QString::fromLocal8Bit(cmd)));
            reply("ERR unknown command\r\n");
        }
    }

    void handleCommand(QTcpSocket *socket, const QByteArray &cmd)
    {
        handleCommand(cmd, [socket](const QByteArray &data) {
            socket->write(data);
        });

        if (cmd == "quit") {
            socket->disconnectFromHost();
        }
    }

    bool setLed(bool on)
    {
        const unsigned char value = on ? 1 : 0;

        if (ledFd < 0) {
            return false;
        }

        const ssize_t written = ::write(ledFd, &value, sizeof(value));
        if (written < 0) {
            qWarning() << "write led failed:" << strerror(errno);
            logEvent(QString("error write led errno=%1").arg(QString::fromLocal8Bit(strerror(errno))));
            return false;
        }

        ledOn = on;
        qInfo() << "led" << (ledOn ? "on" : "off");
        logEvent(QString("led state=%1").arg(ledOn ? "on" : "off"));
        return true;
    }

    QByteArray systemStatus() const
    {
        struct sysinfo info;
        struct utsname uts;
        QString kernel = "unknown";
        QString host = "unknown";
        QString arch = "unknown";

        if (uname(&uts) == 0) {
            kernel = QString("%1 %2").arg(uts.sysname, uts.release);
            host = QString::fromLocal8Bit(uts.nodename);
            arch = QString::fromLocal8Bit(uts.machine);
        }

        if (sysinfo(&info) != 0) {
            return QString("ERR sysinfo failed: %1\r\n")
                .arg(QString::fromLocal8Bit(strerror(errno)))
                .toLocal8Bit();
        }

        const double totalMb = bytesToMb(static_cast<qulonglong>(info.totalram) * info.mem_unit);
        const double freeMb = bytesToMb(static_cast<qulonglong>(info.freeram) * info.mem_unit);
        const double usedMb = totalMb - freeMb;
        const double load1 = static_cast<double>(info.loads[0]) / 65536.0;
        const double load5 = static_cast<double>(info.loads[1]) / 65536.0;
        const double load15 = static_cast<double>(info.loads[2]) / 65536.0;

        return QString("sys:\r\n"
                       "  host=%1\r\n"
                       "  kernel=%2\r\n"
                       "  arch=%3\r\n"
                       "  uptime=%4s\r\n"
                       "  load=%5 %6 %7\r\n"
                       "  memory=%8/%9MB free=%10MB\r\n"
                       "  processes=%11\r\n"
                       "  threads=%12\r\n"
                       "  led=%13\r\n"
                       "  key_count=%14\r\n"
                       "  last_key_code=%15\r\n"
                       "  input=%16\r\n"
                       "  uart=%17\r\n"
                       "  log=%18\r\n")
            .arg(host)
            .arg(kernel)
            .arg(arch)
            .arg(info.uptime)
            .arg(load1, 0, 'f', 2)
            .arg(load5, 0, 'f', 2)
            .arg(load15, 0, 'f', 2)
            .arg(usedMb, 0, 'f', 1)
            .arg(totalMb, 0, 'f', 1)
            .arg(freeMb, 0, 'f', 1)
            .arg(info.procs)
            .arg(readThreadCount())
            .arg(ledOn ? "on" : "off")
            .arg(keyCount)
            .arg(lastKeyCode)
            .arg(keyDevicePath.isEmpty() ? "disabled" : keyDevicePath)
            .arg(serialDevicePath.isEmpty() ? "disabled" : serialDevicePath)
            .arg(logFilePath.isEmpty() ? "disabled" : logFilePath)
            .toLocal8Bit();
    }

    static double bytesToMb(qulonglong bytes)
    {
        return static_cast<double>(bytes) / 1024.0 / 1024.0;
    }

    static int readThreadCount()
    {
        QDir taskDir("/proc/self/task");
        const QStringList entries = taskDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (entries.isEmpty()) {
            return -1;
        }
        return entries.size();
    }

    static QByteArray helpText()
    {
        return "commands:\r\n"
               "  help\r\n"
               "  led set on | led set off | led set toggle\r\n"
               "  led get\r\n"
               "  sys get\r\n"
               "  quit\r\n"
               "legacy:\r\n"
               "  on | off | toggle | status | sys\r\n";
    }

    bool openInputDevice()
    {
        inputFd = ::open(keyDevicePath.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK);
        if (inputFd < 0) {
            logEvent(QString("error open input path=%1 errno=%2")
                         .arg(keyDevicePath, QString::fromLocal8Bit(strerror(errno))));
            return false;
        }

        inputNotifier = new QSocketNotifier(inputFd, QSocketNotifier::Read, this);
        connect(inputNotifier, &QSocketNotifier::activated, this, &LedServer::onInputActivated);

        qInfo() << "input key notifier started:" << keyDevicePath;
        logEvent(QString("input started path=%1 mode=nonblock").arg(keyDevicePath));
        return true;
    }

    bool openSerialDevice()
    {
        serialFd = ::open(serialDevicePath.toLocal8Bit().constData(), O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (serialFd < 0) {
            logEvent(QString("error open uart path=%1 errno=%2")
                         .arg(serialDevicePath, QString::fromLocal8Bit(strerror(errno))));
            return false;
        }

        struct termios opt;
        if (tcgetattr(serialFd, &opt) != 0) {
            logEvent(QString("error tcgetattr uart path=%1 errno=%2")
                         .arg(serialDevicePath, QString::fromLocal8Bit(strerror(errno))));
            ::close(serialFd);
            serialFd = -1;
            return false;
        }

        cfmakeraw(&opt);
        cfsetispeed(&opt, B115200);
        cfsetospeed(&opt, B115200);
        opt.c_cflag |= (CLOCAL | CREAD);
        opt.c_cflag &= ~CSTOPB;
        opt.c_cflag &= ~PARENB;
        opt.c_cflag &= ~CSIZE;
        opt.c_cflag |= CS8;

        if (tcsetattr(serialFd, TCSANOW, &opt) != 0) {
            logEvent(QString("error tcsetattr uart path=%1 errno=%2")
                         .arg(serialDevicePath, QString::fromLocal8Bit(strerror(errno))));
            ::close(serialFd);
            serialFd = -1;
            return false;
        }

        serialNotifier = new QSocketNotifier(serialFd, QSocketNotifier::Read, this);
        connect(serialNotifier, &QSocketNotifier::activated, this, &LedServer::onSerialActivated);

        qInfo() << "serial debug started:" << serialDevicePath;
        logEvent(QString("uart started path=%1 baud=115200").arg(serialDevicePath));
        return true;
    }

    void writeSerial(const QByteArray &data)
    {
        if (serialFd < 0 || data.isEmpty()) {
            return;
        }

        const QByteArray payload = data.endsWith("\r\n") ? data : (data + "\r\n");
        const ssize_t written = ::write(serialFd, payload.constData(), payload.size());
        if (written < 0) {
            qWarning() << "write serial failed:" << strerror(errno);
            logEvent(QString("error write uart errno=%1").arg(QString::fromLocal8Bit(strerror(errno))));
        }
    }

    void openLogFile()
    {
        if (logFilePath.isEmpty()) {
            return;
        }

        logFile.setFileName(logFilePath);
        if (!logFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
            qWarning() << "open log file failed:" << logFilePath << logFile.errorString();
            logFilePath.clear();
            return;
        }

        logEvent("log opened");
    }

    void logEvent(const QString &message)
    {
        if (!logFile.isOpen()) {
            return;
        }

        const QString line = QString("%1 %2\r\n")
                                 .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz"))
                                 .arg(message);
        logFile.write(line.toLocal8Bit());
        logFile.flush();
    }

    QString ledDevicePath;
    QString keyDevicePath;
    QString serialDevicePath;
    QString logFilePath;
    quint16 listenPort;
    QTcpServer server;
    QSocketNotifier *inputNotifier = nullptr;
    QSocketNotifier *serialNotifier = nullptr;
    int ledFd = -1;
    int inputFd = -1;
    int serialFd = -1;
    bool ledOn = false;
    unsigned int keyCount = 0;
    unsigned short lastKeyCode = 0;
    QByteArray serialBuffer;
    QFile logFile;
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    QString ledDevice = "/dev/gpioled";
    QString keyDevice = "/dev/input/event1";
    QString serialDevice = "/dev/ttymxc1";
    QString logFile = "/tmp/qt_tcp_led_server_input.log";
    quint16 port = 8888;

    if (argc >= 2) {
        ledDevice = argv[1];
    }

    if (argc >= 3) {
        bool ok = false;
        const int parsedPort = QString::fromLocal8Bit(argv[2]).toInt(&ok);
        if (ok && parsedPort > 0 && parsedPort <= 65535) {
            port = static_cast<quint16>(parsedPort);
        }
    }

    if (argc >= 4) {
        keyDevice = argv[3];
        if (keyDevice == "none" || keyDevice == "off" || keyDevice == "-") {
            keyDevice.clear();
        }
    }

    if (argc >= 5) {
        serialDevice = argv[4];
        if (serialDevice == "none" || serialDevice == "off" || serialDevice == "-") {
            serialDevice.clear();
        }
    }

    if (argc >= 6) {
        logFile = argv[5];
        if (logFile == "none" || logFile == "off" || logFile == "-") {
            logFile.clear();
        }
    }

    LedServer server(ledDevice, keyDevice, serialDevice, logFile, port);
    if (!server.start()) {
        return 1;
    }

    return app.exec();
}

#include "main_input.moc"
