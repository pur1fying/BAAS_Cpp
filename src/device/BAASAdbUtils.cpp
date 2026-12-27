#include "device/BAASAdbUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

#include "device/BAASConnectionAttr.h"
#include "device/utils.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.adb");

constexpr const char* kAdbOkay = "OKAY";
constexpr const char* kAdbFail = "FAIL";
constexpr const char* kAdbStat = "STAT";

std::uint32_t read_le32(
        const std::string& data,
        std::size_t offset
) noexcept
{
    if (offset + 4 > data.size()) {
        return 0;
    }
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 1])) << 8u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 2])) << 16u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + 3])) << 24u);
}

struct ScopedSocket {
    BAASSocket_t fd = INVALID_SOCKET;

    explicit ScopedSocket(BAASSocket_t s = INVALID_SOCKET) noexcept
        : fd(s)
    {
    }

    ~ScopedSocket()
    {
        if (fd != INVALID_SOCKET) {
            close_socket(fd);
        }
    }

    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;

    [[nodiscard]] BAASSocket_t release() noexcept
    {
        BAASSocket_t out = fd;
        fd = INVALID_SOCKET;
        return out;
    }
};

void apply_recv_timeout(
        BAASSocket_t sock,
        double timeout_ms
) noexcept
{
#ifdef _WIN32
    const DWORD win_timeout = timeout_ms > 0.0 ? static_cast<DWORD>(timeout_ms) : 0;
    setsockopt(
            sock,
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&win_timeout),
            sizeof(win_timeout)
    );
#elif UNIX_LIKE_PLATFORM
    struct timeval tv{};
    const long long total_us = timeout_ms > 0.0 ? static_cast<long long>(timeout_ms * 1000.0) : 0;
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(total_us / 1000000LL);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>(total_us % 1000000LL);
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

} // namespace

const std::string Network::TCP = "tcp";
const std::string Network::UNIX = "unix";
const std::string Network::DEV = "dev";
const std::string Network::LOCAL = "local";
const std::string Network::LOCAL_RESERVED = "localreserved";
const std::string Network::LOCAL_FILESYSTEM = "localfilesystem";
const std::string Network::LOCAL_ABSTRACT = "localabstract";

bool BAASAdbConnection::checkServer(
        const std::string& host,
        const std::string& port
)
{
    ScopedSocket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (sock.fd == INVALID_SOCKET) {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(std::atoi(port.c_str())));
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    return connect(sock.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != SOCKET_ERROR;
}

BAASAdbConnection::BAASAdbConnection(
        const std::string& host,
        const std::string& port,
        double socket_timeout
)
    : host(host),
      port(port),
      serial(host + ":" + port),
      socket_timeout(socket_timeout)
{
    connection = safeCreateSocket();
}

BAASAdbConnection::BAASAdbConnection(
        const std::string& serial,
        double socket_timeout
)
    : serial(serial),
      socket_timeout(socket_timeout)
{
    const auto hostPort = serialToHostPort(serial);
    if (hostPort.first.empty() || hostPort.second.empty()) {
        throw ValueError("Invalid serial : " + serial);
    }
    host = hostPort.first;
    port = hostPort.second;
    connection = safeCreateSocket();
}

BAASAdbConnection::BAASAdbConnection(BAASAdbConnection&& other) noexcept
    : host(std::move(other.host)),
      port(std::move(other.port)),
      serial(std::move(other.serial)),
      connection(other.connection),
      serverAddr(other.serverAddr),
      socket_timeout(other.socket_timeout),
      closeSocketWhenDestruct(other.closeSocketWhenDestruct)
{
    other.connection = INVALID_SOCKET;
    other.closeSocketWhenDestruct = false;
}

BAASAdbConnection& BAASAdbConnection::operator=(BAASAdbConnection&& other) noexcept
{
    if (this != &other) {
        if (closeSocketWhenDestruct && connection != INVALID_SOCKET) {
            close_socket(connection);
        }
        host = std::move(other.host);
        port = std::move(other.port);
        serial = std::move(other.serial);
        connection = other.connection;
        serverAddr = other.serverAddr;
        socket_timeout = other.socket_timeout;
        closeSocketWhenDestruct = other.closeSocketWhenDestruct;
        other.connection = INVALID_SOCKET;
        other.closeSocketWhenDestruct = false;
    }
    return *this;
}

BAASAdbConnection::~BAASAdbConnection()
{
    if (closeSocketWhenDestruct && connection != INVALID_SOCKET) {
        close_socket(connection);
        connection = INVALID_SOCKET;
    }
}

std::string BAASAdbConnection::readFully(int length) const
{
    int remaining = length;
    std::string res;
    if (remaining <= 0 || connection == INVALID_SOCKET) {
        return res;
    }
    res.reserve(static_cast<std::size_t>(remaining));
    char buffer[1024];
    while (remaining > 0) {
        const int chunk = remaining < 1024 ? remaining : 1024;
        const int oneTimeLen = recv(connection, buffer, chunk, 0);
        if (oneTimeLen <= 0) {
            break;
        }
        res.append(buffer, static_cast<std::size_t>(oneTimeLen));
        remaining -= oneTimeLen;
    }
    return res;
}

bool BAASAdbConnection::readUntilClose(std::string& res) const
{
    res.clear();
    while (true) {
        std::string temp = readFully(4096);
        if (temp.empty()) {
            break;
        }
        res += temp;
    }
    return true;
}

bool BAASAdbConnection::sendMessage(const std::string& data) const
{
    const std::string payload = BAASStringUtil::int2hex(static_cast<int>(data.length())) + data;
    return send(connection, payload.c_str(), static_cast<int>(payload.length()), 0) != SOCKET_ERROR;
}

bool BAASAdbConnection::checkOKAY() const
{
    const std::string data = readFully(4);
    if (data == kAdbOkay) {
        return true;
    }
    if (data == kAdbFail) {
        throw AdbError(readAdbReturnMessage());
    }
    throw AdbError("UNKNOWN ADB ERROR.");
}

bool BAASAdbConnection::checkSTAT() const
{
    const std::string data = readFully(4);
    if (data == kAdbStat) {
        return true;
    }
    if (data == kAdbFail) {
        throw AdbError(readAdbReturnMessage());
    }
    throw AdbError("UNKNOWN ADB ERROR.");
}

std::string BAASAdbConnection::readAdbReturnMessage() const
{
    const std::string len_hex = readFully(4);
    if (len_hex.size() < 4) {
        return {};
    }
    const int length = BAASStringUtil::hex2int(len_hex, 4);
    return readFully(length);
}

BAASSocket_t BAASAdbConnection::createSocket()
{
    ScopedSocket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (sock.fd == INVALID_SOCKET) {
        throw ConnectionError("Failed to allocate TCP socket for ADB connection.");
    }
    serverAddr = sockaddr_in{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(static_cast<unsigned short>(std::atoi(port.c_str())));
    inet_pton(AF_INET, host.c_str(), &serverAddr.sin_addr);
    if (connect(sock.fd, reinterpret_cast<sockaddr*>(&serverAddr), sizeof(serverAddr)) == SOCKET_ERROR) {
        throw ConnectionRefusedError();
    }
    apply_recv_timeout(sock.fd, socket_timeout);

    if (closeSocketWhenDestruct && connection != INVALID_SOCKET) {
        close_socket(connection);
    }
    connection = sock.release();
    return connection;
}

BAASSocket_t BAASAdbConnection::safeCreateSocket()
{
    try {
        return createSocket();
    } catch (const ConnectionRefusedError&) {
        const std::string adb_bin = BAASConnectionAttr::adb_binary();
        std::filesystem::path adb_exe;
        if (!BAASTextUtil::try_utf8_to_path(adb_bin, adb_exe)) {
            adb_exe = std::filesystem::path(adb_bin);
        }
        // Keep timeout_ms=0 and streams uncaptured so the spawned adb daemon survives return.
        BAASProcessOptions options;
        options.capture_stdout = false;
        options.capture_stderr = false;
        const BAASProcessResult res = BAASSystemUtil::run_process(adb_exe, {"start-server"}, options);
        if (!res.ok()) {
            throw RuntimeError(
                    "Failed to execute ADB start-server (" + adb_bin + "): " + res.error_message
            );
        }
    }

    for (int i = 0; i < 30; ++i) {
        try {
            return createSocket();
        } catch (const ConnectionRefusedError&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    throw ConnectionError("Failed to connect to ADB server at " + serial + " after 30 retries.");
}

BAASSocket_t BAASAdbConnection::getConnection() const noexcept
{
    return connection;
}

BAASSocket_t BAASAdbConnection::releaseSocket() noexcept
{
    BAASSocket_t out = connection;
    connection = INVALID_SOCKET;
    closeSocketWhenDestruct = false;
    return out;
}

bool BAASAdbConnection::setCloseSocketWhenDestruct(bool state) noexcept
{
    closeSocketWhenDestruct = state;
    return true;
}

BAASAdbBaseClient::BAASAdbBaseClient() = default;

BAASAdbBaseClient::BAASAdbBaseClient(
        const std::string& serial,
        double socketTimeout
)
    : serial(serial),
      socketTimeout(socketTimeout)
{
    const auto pos = serial.find(':');
    if (pos == std::string::npos) {
        throw ValueError("Invalid serial : " + serial);
    }
    host = serial.substr(0, pos);
    port = serial.substr(pos + 1);
}

BAASAdbBaseClient::BAASAdbBaseClient(
        const std::string& host,
        const std::string& port,
        double socketTimeout
)
    : host(host),
      port(port),
      serial(host + ":" + port),
      socketTimeout(socketTimeout)
{
}

std::unique_ptr<BAASAdbConnection> BAASAdbBaseClient::makeConnection(double timeout)
{
    const double effective_timeout = (timeout == 0.0) ? socketTimeout : timeout;
    return std::make_unique<BAASAdbConnection>(host, port, effective_timeout);
}

int BAASAdbBaseClient::serverVersion()
{
    BAASAdbConnection conn(host, port, socketTimeout);
    conn.sendMessage("host:version");
    conn.checkOKAY();
    const std::string versionHex = conn.readAdbReturnMessage();
    return BAASStringUtil::hex2int(versionHex, static_cast<int>(versionHex.length()));
}

bool BAASAdbBaseClient::serverKill()
{
    if (BAASAdbConnection::checkServer(host, port)) {
        BAASAdbConnection conn(host, port, socketTimeout);
        conn.sendMessage("host:kill");
        conn.checkOKAY();
    }
    return true;
}

std::string BAASAdbBaseClient::connect(
        const std::string& address,
        double timeout
)
{
    BAASAdbConnection conn(host, port, timeout);
    conn.sendMessage("host:connect:" + address);
    conn.checkOKAY();
    return conn.readAdbReturnMessage();
}

std::string BAASAdbBaseClient::disconnect(
        const std::string& address,
        double timeout
)
{
    try {
        BAASAdbConnection conn(host, port, timeout);
        conn.sendMessage("host:disconnect:" + address);
        conn.checkOKAY();
        return conn.readAdbReturnMessage();
    } catch (const AdbError& e) {
        return e.what();
    }
}

const std::string& BAASAdbBaseClient::getHost() const noexcept
{
    return host;
}

const std::string& BAASAdbBaseClient::getPort() const noexcept
{
    return port;
}

const std::string& BAASAdbBaseClient::getSerial() const noexcept
{
    return serial;
}

BAASAdbBaseDevice::BAASAdbBaseDevice(
        BAASAdbBaseClient* client,
        const std::string& serial,
        int transportId
)
    : client(client),
      serial(serial),
      transportId(transportId)
{
}

BAASAdbBaseDevice::~BAASAdbBaseDevice() = default;

std::unique_ptr<BAASAdbConnection> BAASAdbBaseDevice::openTransport(
        const std::string& command,
        double socketTimeout
)
{
    auto conn = client->makeConnection(socketTimeout);
    if (!command.empty()) {
        if (transportId != 0) {
            conn->sendMessage("host-transport-id:" + std::to_string(transportId) + ":" + command);
        } else {
            conn->sendMessage("host-serial:" + serial + ":" + command);
        }
        conn->checkOKAY();
    } else {
        if (transportId != 0) {
            conn->sendMessage("host:transport-id:" + std::to_string(transportId));
        } else {
            conn->sendMessage("host:transport:" + serial);
        }
        conn->checkOKAY();
    }
    return conn;
}

std::string BAASAdbBaseDevice::getCommandResult(
        const std::string& command,
        double socketTimeout
)
{
    auto conn = openTransport(command, socketTimeout);
    conn->sendMessage(command);
    return conn->readAdbReturnMessage();
}

std::string BAASAdbBaseDevice::getState(double socketTimeout)
{
    return getCommandResult("get-state", socketTimeout);
}

std::string BAASAdbBaseDevice::getSerialNo(double socketTimeout)
{
    return getCommandResult("get-serialno", socketTimeout);
}

std::string BAASAdbBaseDevice::getDevPath(double socketTimeout)
{
    return getCommandResult("get-devpath", socketTimeout);
}

std::string BAASAdbBaseDevice::getFeatures(double socketTimeout)
{
    return getCommandResult("features", socketTimeout);
}

std::unique_ptr<BAASAdbConnection> BAASAdbBaseDevice::createConnection(
        const std::string& network,
        const std::string& address
)
{
    static const std::vector<std::string> allNetworks = {
            Network::TCP,
            Network::UNIX,
            Network::DEV,
            Network::LOCAL,
            Network::LOCAL_RESERVED,
            Network::LOCAL_FILESYSTEM,
            Network::LOCAL_ABSTRACT
    };
    if (std::find(allNetworks.begin(), allNetworks.end(), network) == allNetworks.end()) {
        throw TypeError("Invalid Network type : " + network);
    }
    auto conn = openTransport();
    conn->sendMessage(network + ":" + address);
    conn->checkOKAY();
    return conn;
}

std::unique_ptr<BAASAdbConnection> BAASAdbBaseDevice::shellStream(
        const std::string& command,
        double socketTimeout
)
{
    auto conn = openTransport("", socketTimeout);
    conn->sendMessage("shell:" + command);
    conn->checkOKAY();
    return conn;
}

std::unique_ptr<BAASAdbConnection> BAASAdbBaseDevice::shellStream(
        const std::vector<std::string>& commandList,
        double socketTimeout
)
{
    std::string cmd;
    BAASStringUtil::stringJoin(commandList, " ", cmd);
    return shellStream(cmd, socketTimeout);
}

bool BAASAdbBaseDevice::shellBytes(
        const std::string& command,
        std::string& out,
        double socketTimeout
)
{
    auto conn = shellStream(command, socketTimeout);
    conn->readUntilClose(out);
    return true;
}

bool BAASAdbBaseDevice::shellBytes(
        const std::vector<std::string>& commandList,
        std::string& out,
        double socketTimeout
)
{
    std::string cmd;
    BAASStringUtil::stringJoin(commandList, " ", cmd);
    return shellBytes(cmd, out, socketTimeout);
}

std::unique_ptr<BAASAdbConnection> BAASAdbBaseDevice::prepareSync(
        const std::string& path,
        const std::string& cmd
)
{
    auto conn = std::make_unique<BAASAdbConnection>("127.0.0.1", "5037");
    conn->sendMessage("host:transport:" + serial);
    conn->checkOKAY();
    conn->sendMessage("sync:");
    conn->checkOKAY();
    const std::string msg = cmd + BAASStringUtil::changeEndian(static_cast<int>(path.length())) + path;
    send(conn->getConnection(), msg.c_str(), static_cast<int>(msg.length()), 0);
    return conn;
}

int BAASAdbBaseDevice::stat(const std::string& path)
{
    auto conn = prepareSync(path, kAdbStat);
    conn->checkSTAT();
    const std::string data = conn->readFully(12);
    return static_cast<int>(read_le32(data, 4));
}

int BAASAdbBaseDevice::push(
        const std::string& src,
        const std::string& dst,
        int mode,
        bool check
)
{
    if (!(std::filesystem::exists(src) && std::filesystem::is_regular_file(src))) {
        throw PathError("File " + src + " not exists or not a regular file.");
    }
    const std::string dstPath = dst + "," + std::to_string(32768 | mode);
    auto conn = prepareSync(dstPath, "SEND");
    std::ifstream file(src, std::ios::binary);
    const int fileSize = static_cast<int>(std::filesystem::file_size(src));
    char buffer[4096];

    try {
        const BAASSocket_t sock = conn->getConnection();
        while (true) {
            file.read(buffer, sizeof(buffer));
            const int readSize = static_cast<int>(file.gcount());
            if (readSize == 0) {
                const std::string done_head =
                        "DONE" + BAASStringUtil::changeEndian(BAASChronoUtil::getCurrentTimeStamp());
                send(sock, done_head.c_str(), static_cast<int>(done_head.length()), 0);
                break;
            }
            const std::string data_head = "DATA" + BAASStringUtil::changeEndian(readSize);
            send(sock, data_head.c_str(), static_cast<int>(data_head.length()), 0);
            send(sock, buffer, readSize, 0);
        }
        conn->checkOKAY();
        file.close();
    } catch (const AdbError& e) {
        BAAS_LOG_ERROR(kLog, "adb.push_failed", "src", src, "dst", dst, "error", e.what());
        throw AdbError("Push file failed.");
    }

    conn.reset();
    if (check) {
        const int remoteSize = stat(dst);
        if (remoteSize != fileSize) {
            const std::string msg =
                    std::format("Push FAILED. Remote size: {0}, local size: {1}", remoteSize, fileSize);
            BAAS_LOG_ERROR(
                    kLog,
                    "adb.push_size_mismatch",
                    "dst",
                    dst,
                    "remote_size",
                    remoteSize,
                    "local_size",
                    fileSize
            );
            throw AdbError(msg);
        }
    }
    BAAS_LOG_INFO(kLog, "adb.push_succeeded", "src", src, "dst", dst, "bytes", fileSize);
    return fileSize;
}

std::string BAASAdbBaseDevice::getSerial() const
{
    return serial;
}

BAASAdbDevice::BAASAdbDevice(
        BAASAdbBaseClient* client,
        const std::string& serial,
        int transportId
)
    : BAASAdbBaseDevice(client, serial, transportId)
{
}

BAASAdbDevice::~BAASAdbDevice() = default;

BAASAdbClient::BAASAdbClient()
    : BAASAdbBaseClient("127.0.0.1:5037", 3000.0)
{
}

BAASAdbClient::BAASAdbClient(
        const std::string& serial,
        double socketTimeout
)
    : BAASAdbBaseClient(serial, socketTimeout)
{
}

BAASAdbClient::BAASAdbClient(
        const std::string& host,
        const std::string& port,
        double socketTimeout
)
    : BAASAdbBaseClient(host, port, socketTimeout)
{
}

void BAASAdbClient::list_device(std::vector<std::pair<std::string, int>>& devices)
{
    devices.clear();
    BAASAdbConnection conn("127.0.0.1", "5037", 3000.0);
    conn.sendMessage("host:devices");
    conn.checkOKAY();
    const std::string data = conn.readAdbReturnMessage();
    std::size_t i = 0;
    const std::size_t length = data.length();
    std::string dev_serial;
    std::string status;
    while (i < length) {
        while (i < length && data[i] != '\t') {
            dev_serial += data[i++];
        }
        if (i < length) {
            ++i;
        }
        while (i < length && data[i] != '\n') {
            status += data[i++];
        }
        if (i < length) {
            ++i;
        }
        if (!status.empty() && status.back() == '\r') {
            status.pop_back();
        }
        if (dev_serial.empty()) {
            status.clear();
            continue;
        }
        if (status == "offline") {
            devices.emplace_back(dev_serial, 0);
        } else if (status == "device") {
            devices.emplace_back(dev_serial, 1);
        } else if (status == "unauthorized") {
            devices.emplace_back(dev_serial, 2);
        } else {
            devices.emplace_back(dev_serial, 3);
        }
        dev_serial.clear();
        status.clear();
    }
}

std::vector<std::unique_ptr<BAASAdbDevice>> BAASAdbClient::iter_device()
{
    std::vector<std::unique_ptr<BAASAdbDevice>> devices;
    std::vector<std::pair<std::string, int>> dList;
    list_device(dList);
    for (const auto& entry : dList) {
        if (entry.second == 1) {
            devices.push_back(std::make_unique<BAASAdbDevice>(this, entry.first));
        }
    }
    return devices;
}

std::unique_ptr<BAASAdbDevice> BAASAdbClient::device(const std::string& target_serial)
{
    return std::make_unique<BAASAdbDevice>(this, target_serial);
}

BAASAdbClient adb;

BAAS_NAMESPACE_END
