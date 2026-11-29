#pragma once

// ===== stio.h：05 流式侧门面（应用层唯一可见面） =====
// 落地偏移（相对 doc/modules/05-device-io.md，用法一致、形微调）：
//   · PcmShell 库薄壳接口上移本文件（doc 住 stio.cc）：注入缝（attach 工厂参数，见
//     决策记录：设备先 mock）要求接口对测试可见；真机实现 AlsaPcmShell 仍住 stio.cc。
//   · readi/writei 返回 int（≥0 字节 / <0 = -errno）：doc 的 size_t/bool 形给不出
//     recover(int err) 所需的错误码，对齐 ALSA 原生负错误码约定。
//   · attach 增 PeerId target（采集写目标 / 播放拉取的对端环）与 PcmFactory 注入缝。
//   · 播放取块经 02 拉取门面 take_data（决策记录），非 doc 图的"环 → 线程"直取；
//     start(播放) 同步预拉一次——起播前积压的块就地归还不播（陈旧音频）。
//   · 壳以 shared_ptr 持有：注入缝允许测试与流共享同一壳实例驱动与观察。
// 详见 doc/modules/05-device-io.md。

#include <functional>
#include <memory>
#include <span>

#include "dev.h"
#include "disp.h"
#include "ipc.h"

// ===== 库薄壳接口（注入缝）：真机 = AlsaPcmShell（stio.cc），测试 = 假壳 =====
// 四个原语对应 ALSA：poll 就绪等待 / 读一拍 / 写一拍 / xrun 自愈。
class PcmShell {
public:
    virtual ~PcmShell() = default;
    virtual bool wait(int timeout_ms) = 0;                  // 就绪等待：true = 可读写，false = 超时
    virtual int  readi(std::span<std::byte>) = 0;           // 采集一拍：≥0 字节，<0 = -errno
    virtual int  writei(std::span<const std::byte>) = 0;    // 播放一拍：≥0 字节，<0 = -errno
    virtual void recover(int err) = 0;                      // xrun 自愈（snd_pcm_recover）
};

using PcmShellPtr = std::shared_ptr<PcmShell>;
using PcmFactory  = std::function<PcmShellPtr(const StreamSpec&)>;   // 开壳失败返回空壳指针

class StreamIo;                     // 资源聚合体（定义在实现文件）：应用层只见名字，用指针/引用持有

struct StreamIoDeleter {            // 删除器住实现文件（同 DispatcherPtr/IpcPtr）
    void operator()(StreamIo*) const;
};
using StreamIoPtr = std::unique_ptr<StreamIo, StreamIoDeleter>;

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
namespace stio {
StreamIoPtr create(Dispatcher&, Ipc&);   // 资源出生（RAII）：采集/播放线程的宿主
PcmFactory  default_pcm_factory();       // 生产默认：真 ALSA 壳（无声卡时开壳失败 → attach 返 0）

DeviceId attach(StreamIo&, const StreamSpec&, PipeId events, PeerId target,
                PcmFactory factory = default_pcm_factory());   // 开壳挂接一条流；失败返 0
bool     start(StreamIo&, DeviceId);     // 启流：起采集/播放线程（幂等：已在跑返 true）
void     detach(StreamIo&, DeviceId);    // 停流摘除：停线程 → 出表（重复 detach 安全）
void     stop(StreamIo&);                // 资源死：停全部线程 → 摘表；幂等；之后门面一律拒绝（live）
}
