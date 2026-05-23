/*
 * Copyright (C) 2019 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <binder/IPCThreadState.h>
#include <binder/ProcessState.h>
#include <binder/Status.h>
#include <sys/timerfd.h>
#include <utils/Looper.h>
#include <utils/StrongPointer.h>

#include "Access.h"
#include "ServiceManager.h"

using ::android::Access;
using ::android::IPCThreadState;
using ::android::Looper;
using ::android::LooperCallback;
using ::android::ProcessState;
using ::android::ServiceManager;
using ::android::sp;
using ::android::base::SetProperty;
using ::android::os::IServiceManager;

class BinderCallback : public LooperCallback {
public:
    static sp<BinderCallback> setupTo(const sp<Looper>& looper) {
        sp<BinderCallback> cb = sp<BinderCallback>::make();

        int binder_fd = -1;
        IPCThreadState::self()->setupPolling(&binder_fd);
        LOG_ALWAYS_FATAL_IF(binder_fd < 0, "Failed to setupPolling: %d", binder_fd);

        int ret = looper->addFd(binder_fd,
                                Looper::POLL_CALLBACK,
                                Looper::EVENT_INPUT,
                                cb,
                                nullptr /*data*/);
        LOG_ALWAYS_FATAL_IF(ret != 1, "Failed to add binder FD to Looper");

        return cb;
    }

    int handleEvent(int /* fd */, int /* events */, void* /* data */) override {
        IPCThreadState::self()->handlePolledCommands();
        return 1;  // Continue receiving callbacks.
    }
};

// LooperCallback for IClientCallback
class ClientCallbackCallback : public LooperCallback {
public:
    static sp<ClientCallbackCallback> setupTo(const sp<Looper>& looper, const sp<ServiceManager>& manager) {
        sp<ClientCallbackCallback> cb = sp<ClientCallbackCallback>::make(manager);

        int fdTimer = timerfd_create(CLOCK_MONOTONIC, 0 /*flags*/);
        LOG_ALWAYS_FATAL_IF(fdTimer < 0, "Failed to timerfd_create: fd: %d err: %d", fdTimer, errno);

        itimerspec timespec {
            .it_interval = {
                .tv_sec = 5,
                .tv_nsec = 0,
            },
            .it_value = {
                .tv_sec = 5,
                .tv_nsec = 0,
            },
        };

        int timeRes = timerfd_settime(fdTimer, 0 /*flags*/, &timespec, nullptr);
        LOG_ALWAYS_FATAL_IF(timeRes < 0, "Failed to timerfd_settime: res: %d err: %d", timeRes, errno);

        int addRes = looper->addFd(fdTimer,
                                   Looper::POLL_CALLBACK,
                                   Looper::EVENT_INPUT,
                                   cb,
                                   nullptr);
        LOG_ALWAYS_FATAL_IF(addRes != 1, "Failed to add client callback FD to Looper");

        return cb;
    }

    int handleEvent(int fd, int /*events*/, void* /*data*/) override {
        uint64_t expirations;
        int ret = read(fd, &expirations, sizeof(expirations));
        if (ret != sizeof(expirations)) {
            ALOGE("Read failed to callback FD: ret: %d err: %d", ret, errno);
        }

        mManager->handleClientCallbacks();
        return 1;  // Continue receiving callbacks.
    }
private:
    friend sp<ClientCallbackCallback>;
    ClientCallbackCallback(const sp<ServiceManager>& manager) : mManager(manager) {}
    sp<ServiceManager> mManager;
};
/*
在 Android 系统中,Service Manager 进程会先于 Zygote 进程启动.
Service Manager 进程在 Binder 进程间通信机制中是一个非常重要的守护进程,它用于管理系统中的各种服务,其最核心的两个功能是查询和注册服务.
Service Manager 进程的启动过程主要分为以下三步：
1. 打开 binder 驱动：通过调用 binder_open 函数,使用 open 系统调用打开 binder 设备驱动,并进行内存映射.
2. 注册成为 binder 服务的大管家：使用 binder_become_context_manager 函数,通过 ioctl 与 binder 驱动进行交互,完成相关注册操作.
3. 进入无限循环,处理 client 端发来的请求：调用 binder_loop 函数,在循环中等待并处理客户端的请求.
*/
int main(int argc, char** argv) {
    android::base::InitLogging(argv, android::base::KernelLogger);

    if (argc > 2) {
        LOG(FATAL) << "usage: " << argv[0] << " [binder driver]";
    }

    // 根据参数确认代码的设备是 binder 还是 vndbinder
    const char* driver = argc == 2 ? argv[1] : "/dev/binder";

    LOG(INFO) << "Starting sm instance on " << driver;

    // 进行 binder 驱动的初始化
    sp<ProcessState> ps = ProcessState::initWithDriver(driver);
    // 告知驱动最大线程数,并设定 servicemanager 的线程最大数
    ps->setThreadPoolMaxThreadCount(0);
    // 设置调用限制, FATAL_IF_NOT_ONEWA 意思是: 在阻塞调用时中止进程
    // oneway 限制, ServiceManager 发起的 Binder 调用必须是单向,否则打印堆栈日志提示
    ps->setCallRestriction(ProcessState::CallRestriction::FATAL_IF_NOT_ONEWAY);

    IPCThreadState::self()->disableBackgroundScheduling(true);

    // 实例化 ServiceManager, ServiceManager 是 Binder 服务的管理类,它允许注册和获取服务实例,传入 access 类用于 selinux 鉴权
    sp<ServiceManager> manager = sp<ServiceManager>::make(std::make_unique<Access>());
    //将 manager 对象自己注册成名字是 "manager" 的服务,作为一个特殊 service 添加进来
    if (!manager->addService("manager", manager, false /*allowIsolated*/, IServiceManager::DUMP_FLAG_PRIORITY_DEFAULT).isOk()) {
        LOG(ERROR) << "Could not self register servicemanager";
    }

    // 将 manager 对象设置为当前线程的上下文对象, IPCThreadState 是 Binder 的线程状态类,用来管理每个线程的 Binder 环境
    IPCThreadState::self()->setTheContextObject(manager);
    // 将当前线程设置为上下文管理器,使得当前线程成为 Binder 的上下文管理器
    ps->becomeContextManager();

    sp<Looper> looper = Looper::prepare(false /*allowNonCallbacks*/);

    // 将 BinderCallback 设置到 looper 中,用于处理 Binder 通信的回调.BinderCallback 是自定义的回调类,用于处理 Binder 通信的回调事件
    BinderCallback::setupTo(looper);
    // 将 ClientCallbackCallback 设置到 looper 中,用于处理客户端回调的回调事件.ClientCallbackCallback 是自定义的回调类,用于处理客户端回调的回调事件
    ClientCallbackCallback::setupTo(looper, manager);

#ifndef VENDORSERVICEMANAGER
    if (!SetProperty("servicemanager.ready", "true")) {
        LOG(ERROR) << "Failed to set servicemanager ready property";
    }
#endif

    while(true) {
        // 通过 looper->pollAll(-1) 等待和处理事件. pollAll(-1) 表示等待直到有事件到达才返回
        looper->pollAll(-1);
    }

    // should not be reached
    return EXIT_FAILURE;
}
