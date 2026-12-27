#ifndef BAAS_CPP_DEVICE_BAASADBUTILS_H_
#define BAAS_CPP_DEVICE_BAASADBUTILS_H_

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "BAASSocket.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class Network {
public:
    static const std::string TCP;
    static const std::string UNIX;
    static const std::string DEV;
    static const std::string LOCAL;
    static const std::string LOCAL_RESERVED;
    static const std::string LOCAL_FILESYSTEM;
    static const std::string LOCAL_ABSTRACT;
};

class ConnectionRefusedError : public ConnectionError {
public:
    ConnectionRefusedError()
        : ConnectionError("Connection refused")
    {
    }
};

class AdbError : public BAASException {
public:
    AdbError()
        : BAASException("Adb Error")
    {
    }

    explicit AdbError(const std::string& msg)
        : BAASException(msg.empty() ? std::string("Adb Error") : msg)
    {
    }
};

class BAASAdbConnection {
public:
    static bool checkServer(
            const std::string& host,
            const std::string& port
    );

    BAASAdbConnection() = default;

    BAASAdbConnection(
            const std::string& host,
            const std::string& port,
            double socket_timeout = 3000.0
    );

    explicit BAASAdbConnection(
            const std::string& serial,
            double socket_timeout = 3000.0
    );

    BAASAdbConnection(const BAASAdbConnection&) = delete;
    BAASAdbConnection& operator=(const BAASAdbConnection&) = delete;

    BAASAdbConnection(BAASAdbConnection&& other) noexcept;
    BAASAdbConnection& operator=(BAASAdbConnection&& other) noexcept;

    ~BAASAdbConnection();

    [[nodiscard]] std::string readFully(int length) const;

    bool readUntilClose(std::string& res) const;

    bool sendMessage(const std::string& data) const;

    bool checkOKAY() const;

    bool checkSTAT() const;

    [[nodiscard]] std::string readAdbReturnMessage() const;

    BAASSocket_t createSocket();

    BAASSocket_t safeCreateSocket();

    [[nodiscard]] BAASSocket_t getConnection() const noexcept;

    [[nodiscard]] BAASSocket_t releaseSocket() noexcept;

    bool setCloseSocketWhenDestruct(bool state) noexcept;

protected:
    std::string host;
    std::string port;
    std::string serial;
    BAASSocket_t connection = INVALID_SOCKET;
    sockaddr_in serverAddr{};
    double socket_timeout = 3000.0;
    bool closeSocketWhenDestruct = true;
};

class BAASAdbBaseClient {
public:
    BAASAdbBaseClient();

    explicit BAASAdbBaseClient(
            const std::string& serial,
            double socketTimeout = 3000.0
    );

    BAASAdbBaseClient(
            const std::string& host,
            const std::string& port,
            double socketTimeout = 3000.0
    );

    virtual ~BAASAdbBaseClient() = default;

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> makeConnection(double socketTimeout = 0.0);

    int serverVersion();

    bool serverKill();

    std::string connect(
            const std::string& address,
            double timeout = 3000.0
    );

    std::string disconnect(
            const std::string& address,
            double timeout = 3000.0
    );

    [[nodiscard]] const std::string& getHost() const noexcept;

    [[nodiscard]] const std::string& getPort() const noexcept;

    [[nodiscard]] const std::string& getSerial() const noexcept;

    [[nodiscard]] double getSocketTimeout() const noexcept;

    [[nodiscard]] static std::string default_host();

    [[nodiscard]] static std::string default_port();

protected:
    std::string host;
    std::string port;
    std::string serial;
    double socketTimeout = 3000.0;
};

class BAASAdbBaseDevice {
public:
    BAASAdbBaseDevice(
            BAASAdbBaseClient* client,
            const std::string& serial,
            int transportId = 0
    );

    virtual ~BAASAdbBaseDevice();

    [[nodiscard]] std::string getSerial() const;

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> openTransport(
            const std::string& command = "",
            double socketTimeout = 60000.0
    );

    std::string getCommandResult(
            const std::string& command,
            double socketTimeout = 60000.0
    );

    std::string getState(double socketTimeout = 60000.0);

    std::string getSerialNo(double socketTimeout = 60000.0);

    std::string getDevPath(double socketTimeout = 60000.0);

    std::string getFeatures(double socketTimeout = 60000.0);

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> createConnection(
            const std::string& network,
            const std::string& address
    );

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> shellStream(
            const std::string& command,
            double socketTimeout = 3000.0
    );

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> shellStream(
            const std::vector<std::string>& commandList,
            double socketTimeout = 3000.0
    );

    bool shellBytes(
            const std::string& command,
            std::string& out,
            double socketTimeout = 3000.0
    );

    bool shellBytes(
            const std::vector<std::string>& commandList,
            std::string& out,
            double socketTimeout = 3000.0
    );

    [[nodiscard]] std::unique_ptr<BAASAdbConnection> prepareSync(
            const std::string& path,
            const std::string& cmd
    );

    int stat(const std::string& path);

    int push(
            const std::string& src,
            const std::string& dst,
            int mode = 493,
            bool check = true
    );

protected:
    BAASAdbBaseClient* client = nullptr;
    std::string serial;
    int transportId = 0;
};

class BAASAdbDevice : public BAASAdbBaseDevice {
public:
    BAASAdbDevice(
            BAASAdbBaseClient* client,
            const std::string& serial,
            int transportId = 0
    );

    ~BAASAdbDevice() override;
};

class BAASAdbClient : public BAASAdbBaseClient {
public:
    BAASAdbClient();

    BAASAdbClient(
            const std::string& serial,
            double socketTimeout = 3000.0
    );

    BAASAdbClient(
            const std::string& host,
            const std::string& port,
            double socketTimeout = 3000.0
    );

    static void list_device(std::vector<std::pair<std::string, int>>& devices);

    static void list_device(
            std::vector<std::pair<std::string, int>>& devices,
            const std::string& host,
            const std::string& port,
            double socketTimeout = 3000.0
    );

    [[nodiscard]] std::vector<std::unique_ptr<BAASAdbDevice>> iter_device();

    [[nodiscard]] std::unique_ptr<BAASAdbDevice> device(const std::string& serial);
};

extern BAASAdbClient adb;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_BAASADBUTILS_H_
