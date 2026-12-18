#include "BreezeEtcd.hpp"
#include "BreezeUtil.hpp"

#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <string>
#include <thread>

namespace
{
    // 重启测试可指定独立的 etcd，日常回归沿用开发环境的注册中心。
    std::string test_url()
    {
        const char *url = std::getenv("BREEZE_TEST_ETCD");
        return url ? url : "http://etcd-service:2379";
    }
}

// 测试服务注册、发现和租约到期后的下线通知。
TEST(BreezeEtcdTest, RegisterAndWatch)
{
    const std::string url = test_url();
    const std::string suffix = BreezeUtil::Random::code();
    const std::string user_service = "breeze_user_" + suffix;
    const std::string order_service = "breeze_order_" + suffix;
    const std::string user_address = "127.0.0.1:9001";
    const std::string order_address = "127.0.0.1:9002";

    // 保存回调结果，并让测试线程等待监听线程完成通知。
    std::promise<std::string> user_online;
    std::promise<std::string> order_online;
    std::promise<std::string> user_offline;
    std::promise<std::string> order_offline;
    auto user_online_result = user_online.get_future();
    auto order_online_result = order_online.get_future();
    auto user_offline_result = user_offline.get_future();
    auto order_offline_result = order_offline.get_future();

    SvcWatcher watcher(url, [&](std::string name, std::string addr)
                       {
                            if (name == user_service || name == order_service)
                            {
                                std::cout << "服务上线: " << name << " -> " << addr << std::endl;
                                if (name == user_service)
                                    user_online.set_value(addr);
                                else
                                    order_online.set_value(addr);
                            } }, [&](std::string name, std::string addr)
                       {
                            if (name == user_service || name == order_service)
                            {
                                std::cout << "服务下线: " << name << " -> " << addr << std::endl;
                                if (name == user_service)
                                    user_offline.set_value(addr);
                                else
                                    order_offline.set_value(addr);
                            } });

    {
        // 键 /breeze_user_<随机UUID>/<节点UUID>，值 127.0.0.1:9001。
        SvcProvider user(url, user_service, user_address);
        ASSERT_TRUE(user.registry());
        // 键 /breeze_order_<随机UUID>/<节点UUID>，值 127.0.0.1:9002。
        SvcProvider order(url, order_service, order_address);
        ASSERT_TRUE(order.registry());

        // 发现对象先读取已有节点，再监听后续变化。
        ASSERT_TRUE(watcher.watch());
        ASSERT_EQ(user_online_result.wait_for(std::chrono::seconds(15)), std::future_status::ready);
        EXPECT_EQ(user_online_result.get(), user_address);
        ASSERT_EQ(order_online_result.wait_for(std::chrono::seconds(15)), std::future_status::ready);
        EXPECT_EQ(order_online_result.get(), order_address);
    } // 两个注册对象销毁后停止续租，租约到期时 etcd 删除对应的键。

    // 等待下线回调，确认删除事件中的地址。
    ASSERT_EQ(user_offline_result.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    EXPECT_EQ(user_offline_result.get(), user_address);
    ASSERT_EQ(order_offline_result.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    EXPECT_EQ(order_offline_result.get(), order_address);
}

// 主动撤销本次测试的租约，验证服务在原节点上恢复，随后仍能正常下线。
TEST(BreezeEtcdTest, RegisterAgainAfterLeaseLoss)
{
    using namespace std::chrono_literals;
    const auto url = test_url();
    const auto service = "breeze_recovery_" + BreezeUtil::Random::code();
    const std::string address = "127.0.0.1:9010";
    etcd::Client client(url);
    std::promise<void> restored;
    std::promise<void> offline;
    auto online_result = restored.get_future();
    auto offline_result = offline.get_future();
    int online_count = 0;
    int offline_count = 0;
    SvcWatcher watcher(url, [&](std::string name, std::string addr)
    {
        if (name == service && addr == address && ++online_count == 2)
            restored.set_value();
    }, [&](std::string name, std::string addr)
    {
        if (name == service && addr == address && ++offline_count == 2)
            offline.set_value();
    });

    {
        SvcProvider provider(url, service, address);
        ASSERT_TRUE(provider.registry());
        ASSERT_TRUE(watcher.watch());
        const auto before = client.ls("/" + service + "/").get();
        ASSERT_EQ(before.values().size(), 1u);
        const auto &node = before.value(0);
        ASSERT_TRUE(client.leaserevoke(node.lease()).get().is_ok());

        // 监听端收到重新上线通知后，按旧键验证新租约及节点地址。
        ASSERT_EQ(online_result.wait_for(12s), std::future_status::ready);
        // 等过原来的 3 秒租期，确认新租约持续生效。
        std::this_thread::sleep_for(4s);
        const auto after = client.get(node.key()).get();
        ASSERT_TRUE(after.is_ok());
        EXPECT_NE(after.value().lease(), node.lease());
        EXPECT_EQ(after.value().as_string(), address);
    }
    ASSERT_EQ(offline_result.wait_for(12s), std::future_status::ready);
    const auto remaining = client.ls("/" + service + "/").get();
    ASSERT_TRUE(remaining.is_ok());
    EXPECT_TRUE(remaining.values().empty());
}
