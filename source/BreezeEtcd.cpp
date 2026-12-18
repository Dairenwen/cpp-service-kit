#include "BreezeEtcd.hpp"
#include "BreezeLog.hpp"
#include "BreezeUtil.hpp"
#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

// 负责后台续租或监听的恢复与退出，避免 SDK 回调阻塞主线程
class BreezeEtcdTask
{
    struct Signal
    {
        std::mutex mutex;              // 保护恢复和退出标志
        std::condition_variable ready; // 等待连接中断或服务退出
        bool retry = false;            // 当前连接需要恢复
        bool stop = false;             // 服务正在退出
    };

public:
    // 首次连接同步完成，保证调用方返回时已发布节点或拿到现有节点列表。
    template <typename Open>
    bool start(const std::string &address, Open open)
    {
        auto client = std::make_shared<etcd::Client>(address);
        client->set_grpc_timeout(std::chrono::seconds(2)); // etcd内部为grpc，设置grpc的超时时间为2s
        wait_for_connection(*client);

        auto notify = [signal = _signal]()
        {
            std::lock_guard<std::mutex> lock(signal->mutex);
            signal->retry = true;
            signal->ready.notify_one();
        };
        auto connection = open(*client, notify);
        if (!connection)
            return false;

        _worker = std::thread([signal = _signal, client, open, notify, connection = std::move(connection)]() mutable
                              {
                                while (true)
                                {
                                    std::unique_lock<std::mutex> lock(signal->mutex);
                                    // 正常运行时等待 SDK 通知，恢复失败时每秒再试一次。
                                    if (connection)
                                        signal->ready.wait(lock, [&] { return signal->retry || signal->stop; });
                                    else
                                        signal->ready.wait_for(lock, std::chrono::seconds(1), [&] { return signal->stop; });
                                    if (signal->stop)
                                        return;
                                    signal->retry = false;

                                    // SDK 回收旧连接时会等待回调结束，先让出回调使用的锁
                                    lock.unlock();
                                    connection.reset();
                                    connection = open(*client, notify);
                                } });
        return true;
    }

    ~BreezeEtcdTask()
    {
        {
            std::lock_guard<std::mutex> lock(_signal->mutex);
            _signal->stop = true;
            _signal->ready.notify_one();
        }
        if (_worker.joinable())
            _worker.join();
    }

private:
    std::shared_ptr<Signal> _signal = std::make_shared<Signal>(); // 与 SDK 回调共享的信号
    std::thread _worker;                                          // 负责重建连接和回收旧连接
};

// 等待 etcd 请求成功，再执行注册或监听。
void wait_for_connection(etcd::Client &client)
{
    while (!client.head().get().is_ok())
    {
        WRN("连接etcd服务器失败...");
        std::this_thread::sleep_for(std::chrono::seconds(1)); // 等待 1 秒后重试
    }
}

// 生成当前实例标识，保存服务注册所需的信息。
SvcProvider::SvcProvider(const std::string &reg_center_addr, const std::string &svc_name, const std::string &svc_addr)
    : _reg_center_addr(reg_center_addr),
      _instance_id(BreezeUtil::Random::code()),
      _svc_name(svc_name),
      _svc_addr(svc_addr)
{
}

// 使用服务名称和实例标识生成注册键
std::string SvcProvider::make_key()
{
    std::stringstream ss;
    ss << "/" << _svc_name << "/" << _instance_id;
    return ss.str();
}

// 创建租约，写入 /服务名称/节点标识 和节点地址，并交给 SDK 续租
bool SvcProvider::registry()
{
    _registration = std::make_shared<BreezeEtcdTask>();
    return _registration->start(_reg_center_addr, [key = make_key(), address = _svc_addr](etcd::Client &client, const std::function<void()> &notify) -> std::unique_ptr<etcd::KeepAlive>
                                {
                                    constexpr int ttl = 3;// 设置租约的过期时间为 3 秒
                                    auto lease = client.leasegrant(ttl).get();
                                    if (!lease.is_ok())
                                    {
                                        ERR("创建租约失败: {}", lease.error_message());
                                        return nullptr;
                                    }

                                    // 注册完成后交给 SDK 续租，失败回调只通知后台任务。
                                    auto id = lease.value().lease();
                                    auto resp = client.put(key, address, id).get();
                                    if (!resp.is_ok())
                                    {
                                        ERR("注册服务节点失败: {}", resp.error_message());
                                        return nullptr;
                                    }
                                    auto handler = [key, notify](const std::exception_ptr &)
                                    {
                                        WRN("节点 {} 续租中断，准备重新注册", key);
                                        notify();
                                    };
                                    return std::make_unique<etcd::KeepAlive>(client, handler, ttl, id); });
}

// 保存外部提供的服务上线和下线处理函数。
SvcWatcher::SvcWatcher(const std::string &reg_center_addr, SvcWatcher::ModCallbck &&online_callback, SvcWatcher::ModCallbck &&offline_callback)
    : _reg_center_addr(reg_center_addr),
      _online_callback(std::move(online_callback)), // 移动构造函数，避免拷贝
      _offline_callback(std::move(offline_callback))
{
}

struct ServiceNodes
{
    SvcWatcher::ModCallbck online;              // 服务上线回调
    SvcWatcher::ModCallbck offline;             // 服务下线回调
    std::map<std::string, std::string> entries; // 本地已知节点表，不是 etcd 快照；重连时用它和最新快照对账

    // 节点不在本地表中时上线；地址变化时先下线旧地址，再上线新地址；空地址表示下线。
    void update(const std::string &key, const std::string &address, bool existing = false)
    {
        std::vector<std::string> parts;
        BreezeUtil::STR::split(key, "/", parts);
        if (parts.size() != 2)
            return;

        const auto &name = parts[0];
        auto it = entries.find(key);
        if (it != entries.end())
        {
            if (it->second == address)
                return;
            DBG(" {} 服务下线节点: {}", name, it->second);
            if (offline)
                offline(name, it->second);
            entries.erase(it);
        }
        if (address.empty())
            return;

        entries[key] = address;
        if (existing)
            DBG("已有 {} 节点: {}", name, address);
        else
            DBG(" {} 服务上线节点: {}", name, address);
        if (online)
            online(name, address);
    }
};

// 1. 建立本地节点表；首次监听时为空，重连时保留上次已知状态，用于和新快照对账。
bool SvcWatcher::watch()
{
    auto nodes = std::make_shared<ServiceNodes>(ServiceNodes{_online_callback, _offline_callback, {}});
    _watcher = std::make_shared<BreezeEtcdTask>();
    return _watcher->start(_reg_center_addr, [nodes](etcd::Client &client, const std::function<void()> &notify) -> std::unique_ptr<etcd::Watcher>
                           {
                                // 2. 读取 etcd 当前快照；首次启动和每次重连都会执行这一步。
                                auto resp = client.ls("/").get();
                                if (!resp.is_ok())
                                {
                                    ERR("读取服务节点失败: {}", resp.error_message());
                                    return nullptr;
                                }

                                // 3. 对比本地表和当前快照：本地有、快照没有的节点，视为已下线。
                                auto removed = nodes->entries;
                                for (const auto &value : resp.values())
                                    removed.erase(value.key());
                                for (const auto &entry : removed)
                                    nodes->update(entry.first, {});

                                // 4. 合并快照：本地没有的节点通知上线；仍存在且地址没变的节点不重复通知。
                                for (const auto &value : resp.values())
                                    nodes->update(value.key(), value.as_string(), true);

                                // 5. 处理快照之后的实时事件，并通过同一份本地节点表去重、更新状态。
                                auto callback = [nodes](const etcd::Response &response)
                                {
                                    for (const auto &event : response.events())
                                    {
                                        if (event.event_type() == etcd::Event::EventType::PUT)
                                            nodes->update(event.kv().key(), event.kv().as_string());
                                        else if (event.event_type() == etcd::Event::EventType::DELETE_)
                                            nodes->update(event.kv().key(), {});
                                    }
                                };

                                // 6. 监听非主动结束时通知任务恢复；恢复会重新读取快照并建立监听。
                                auto finished = [notify](bool cancelled)
                                {
                                    if (!cancelled)
                                        notify();
                                };

                                // 7. 从快照版本的下一版开始监听，衔接快照读取期间及之后发生的变化。
        return std::make_unique<etcd::Watcher>(client, "/", resp.index() + 1, callback, finished, true); });
}
