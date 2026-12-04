#pragma once

// ===== txio.h：05 事务侧门面（事务型与事件型设备，应用层唯一可见面） =====
// 事务型设备：阻塞 ioctl 经 01 线程池代跑，完成回流投 450/451；看门狗超时置死 + 403。
// 事件型设备：先走 watch 周期轮询（DeviceSpec.kind = kEvent），产物投 452；
// watch_edge（常驻读申请单）留二期，门面不预留多余原语。
// 设备库以 DeviceShell 注入缝隔离：真机 = libperiphery 壳，测试 = fake；
// 无库/无硬件时 default_device_factory() 返回空，attach 返 0。
// 详见 doc/modules/05-device-io.md。

#include <functional>
#include <memory>

#include "dev.h"
#include "disp.h"
#include "ipc.h"
#include "tmr.h"

// ===== 库薄壳接口（注入缝）：真机 = libperiphery 壳，测试 = 假壳 =====
class DeviceShell {
public:
    virtual ~DeviceShell() = default;
    virtual int sample(uint32_t channel, double& value) = 0;   // 阻塞读：>=0 成功，<0 = -errno
    virtual int command(uint32_t action, double arg) = 0;      // 阻塞写：>=0 成功，<0 = -errno
    virtual int poll_event(uint32_t& code) = 0;                // 1 = 有事件，0 = 无，<0 = -errno
};

using DeviceShellPtr = std::shared_ptr<DeviceShell>;
using DeviceFactory  = std::function<DeviceShellPtr(const DeviceSpec&)>;

class TxnIo;                        // 资源聚合体（定义在实现文件）：应用层只见名字，用指针/引用持有

struct TxnIoDeleter {               // 删除器住实现文件（同 StreamIoPtr / IpcPtr）
    void operator()(TxnIo*) const;
};
using TxnIoPtr = std::unique_ptr<TxnIo, TxnIoDeleter>;

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
namespace txio {
TxnIoPtr create(Dispatcher&, Timer&, Ipc&);   // 资源出生（RAII）：事务/事件设备的宿主
DeviceFactory default_device_factory();       // 生产默认：有真壳返回真壳，否则空工厂

DeviceId attach(TxnIo&, const DeviceSpec&, PipeId events,
                DeviceFactory factory = default_device_factory());   // 开壳挂接；失败返 0

IoId read(TxnIo&, DeviceId, uint32_t channel, PipeId reply);   // 单次读 → 450（事件型 → 452）
IoId command(TxnIo&, const ActuatorCommand&, PipeId reply);    // 动作 → 451
IoId watch(TxnIo&, DeviceId, uint32_t channel, uint64_t period_ns, PipeId reply);
                                                              // 周期订阅：事务型读 450，事件型轮询 452
bool cancel(TxnIo&, IoId);         // 撤订阅/在飞单：模板作废（迟到完成走 settle）
void stop(TxnIo&);                 // 资源死：撤订阅/看门狗 → 等在飞结清 → 关壳
}
