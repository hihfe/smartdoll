#pragma once

// ===== bio.h：07 仿生设备服务契约 + 门面（应用层唯一可见面） =====
// 五服务 = 触摸 / 呼吸 / 体温 / 动作 / 心跳；服务 = 动词表 + 设备绑定，
// 调度只认 SvcId + 动词 + 参数（JSON），查表执行、不写分支。
// 类只在实现文件：应用层只见 BioPtr 与 bio:: 自由函数。
//
// 落地偏移（相对 doc/modules/07-bionic.md，用法一致、形微调）：
//   · create 增设备宿主重载 create(Dispatcher&, Timer&, Ipc&, TxnIo&)：
//     一期具体设备先 mock——07 在本进程内挂 05 事务侧宿主、经注入的 DeviceFactory
//     装假壳；真机阶段换成 05 桩（02 转发）时只换宿主，服务代码不动。
//   · 增 bind(Bio&, const BioDevices&)：五服务 → DeviceId 的绑定。doc 的
//     create 没有设备参数，"服务装配时绑定"缺一处装配口，这里显式补上。
//   · 内部编排与纯函数声明住 src/07-bionic/bio_internal.h（测试白盒可见）。
// 事件定义 = 策略行（policy.h，声明即注册）：满时策略随声明出生，不写分支。
// 详见 doc/modules/07-bionic.md。

#include <cstdint>
#include <memory>
#include <string>

#include "policy.h"
#include "txio.h"   // 设备宿主（TxnIo）与 DeviceId

// 07 号段 600–699：600–609 公共、610–639 触摸、640–669 呼吸、670–689 体温、
// 690–699 心跳（690 内部节拍；动作完成走 602，无独立子段）。
inline constexpr EventDef kTypeSvcState   {600, kBio, Qos::kBlock};     // 服务状态迁移（负载 = SvcStateInfo）
inline constexpr EventDef kTypeSvcError   {601, kBio, Qos::kBlock};     // 服务错误（负载 = SvcErrorInfo）
inline constexpr EventDef kTypeSvcDone    {602, kBio, Qos::kBlock};     // configure/trigger 完成回执（负载 = SvcResult）

inline constexpr EventDef kTypeTouch      {610, kBio, Qos::kBlock};     // 触摸事件（负载 = TouchPoint），滤波/归一化后投行为层

inline constexpr EventDef kTypeBreathTick {640, kBio, Qos::kDropCount}; // 04 用户事件模板（呼吸节拍）：只投 07 自己的服务管道

inline constexpr EventDef kTypeTempReport {670, kBio, Qos::kBlock};     // 温度上报（负载 = TempReport）
inline constexpr EventDef kTypeHeartTick  {690, kBio, Qos::kDropCount}; // 心跳节拍（每拍一次）：只投 07 自己的服务管道

using SvcId = uint32_t;   // 服务编号：五服务固定值（不是发号），0 = 无效

constexpr uint8_t kSvcTouch  = 1;   // 触摸服务
constexpr uint8_t kSvcBreath = 2;   // 呼吸服务
constexpr uint8_t kSvcTemp   = 3;   // 体温服务
constexpr uint8_t kSvcMotion = 4;   // 动作服务
constexpr uint8_t kSvcHeart  = 5;   // 心跳服务

constexpr uint8_t kSvcDown     = 0;   // SvcStateInfo.state：停用
constexpr uint8_t kSvcUp       = 1;   // 启用
constexpr uint8_t kSvcDegraded = 2;   // 降级（设备死波及）

constexpr uint8_t kTouchDown = 1;   // TouchPoint.kind
constexpr uint8_t kTouchUp   = 2;

struct SvcReq {            // configure/trigger 统一请求形（02 RPC 载荷同形）
    SvcId       svc;
    std::string verb;       // 服务动词（动词表行名）：07 查表执行不解释，查无 = kNoSuchVerb
    std::string args;       // 动词参数 JSON（nlohmann/json），各服务自解释
    uint64_t    seq;        // 请求序号（单调发号）：SvcResult 对账，0 = 不对账（07 发号）
};

struct SvcResult {         // kTypeSvcDone 负载
    SvcId    svc;
    uint64_t seq;
    int32_t  status;        // SvcErr：0 = 成功
    uint64_t t_ns;
};

// 错误码：服务级原因（SvcResult.status / SvcErrorInfo.err），独立常量空间——不占 EventType 号段。
enum class SvcErr : int32_t {
    kOk          = 0,
    kNoSuchVerb  = -1,   // 动词不在服务动词表
    kNoSuchAsset = -2,   // 曲线/动作库/节律表无此名
    kBadArgs     = -3,   // 动词参数不合法
    kBusy        = -4,   // 接续位已占（覆盖深度 1，再并发 trigger）
    kDead        = -5,   // 服务降级/设备死（05 kTypeDeviceDead 波及）
    kCancelled   = -6,   // 被 halt/stop 打断
};

// 动作并发语义（doc/modules/07-bionic.md「一单在飞 + 新 trigger 覆盖」）：
// 在飞时首个 play 立即把旧单 kCancelled 结案并挂 pending（深度 1），旧步回执让位后接力；
// pending 已占时再 play 回 kBusy（排队形预留）。服务只执行，不解释动作含义。

struct SvcStateInfo {      // kTypeSvcState 负载
    SvcId    svc;
    uint8_t  state;        // kSvcUp / kSvcDown / kSvcDegraded
    int32_t  why;          // SvcErr（降级死因）
    uint64_t t_ns;
};

struct SvcErrorInfo {      // kTypeSvcError 负载
    SvcId       svc;
    int32_t     err;       // SvcErr
    std::string what;      // 简述（日志用，不作分支判断）
    uint64_t    t_ns;
};

struct TouchPoint {        // kTypeTouch 负载：滤波/合并后的触摸点
    uint32_t part;         // 部位编号（触摸点映射表产物）：语义归 biz-bionic，07 不解释
    uint32_t code;         // 原始码（05 DeviceEventInfo.code 透传，对账用）
    uint8_t  kind;         // kTouchDown / kTouchUp
    uint64_t t_ns;         // 事件时刻（源头打点透传）
};

struct TempReport {        // kTypeTempReport 负载
    SvcId  svc;            // kSvcTemp
    double celsius;        // 换算后温度（05 原始读数 → 物理量换算在服务内）
    double target;         // 当前闭环目标
    bool   heating;        // 加热片在飞状态
    uint64_t t_ns;
};

// 五服务 → 05 设备编号的绑定（一期由装配处按 mock/真壳 attach 结果填）。
struct BioDevices {
    DeviceId touch  = 0;   // 事件型：触摸/按键（kEvent + watch）
    DeviceId breath = 0;   // 事务型：呼吸执行器
    DeviceId temp   = 0;   // 事务型：体温计
    DeviceId heater = 0;   // 事务型：加热片（0 = 无加热器件，只上报不闭环）
    DeviceId motion = 0;   // 事务型：微动马达/舵机
    DeviceId heart  = 0;   // 事务型：专用振动马达
};

namespace bio { class Bio; }        // 资源聚合体（定义在实现文件）：应用层只见名字，用指针/引用持有
using Bio = bio::Bio;                // 全局别名：门面签名与 BioPtr 沿用既有模块形

struct BioDeleter {         // 删除器住实现文件（同 DispatcherPtr/IpcPtr）
    void operator()(Bio*) const;
};
using BioPtr = std::unique_ptr<Bio, BioDeleter>;

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
namespace bio {

// ---- 仿生进程内（07 本体，启动时装配；biz-bionic 同进程直调） ----
BioPtr create(Dispatcher&, Timer&, Ipc&);              // 资源出生（RAII）+ 五服务骨架
BioPtr create(Dispatcher&, Timer&, Ipc&, TxnIo&); // 同上 + 设备宿主（一期同进程 mock）
void   bind(Bio&, const BioDevices&);                  // 五服务设备绑定
void   serve(Bio&);                                    // 登记 RPC 处理器（预留：暂无跨进程客户端）
void   stop(Bio&);                                     // 资源死：停五服务 → 在飞 trigger kCancelled → 注销 02 挂接

// ---- 统一服务契约：四操作同一形，服务由 SvcId 指名 ----
bool start(Bio&, SvcId, PipeId events);      // 服务启用：挂 05 订阅/04 节拍，事件投 events；true = 已启用，
                                             // false = 设备不可用（已回 601）
bool stop(Bio&, SvcId);                      // 服务停用：撤订阅/节拍（资源死 = stop(Bio&)，两形并存）；true = 已停
bool configure(Bio&, const SvcReq&);         // 参数下发：查服务动词表执行，回执 kTypeSvcDone；
                                            // true = 动词已受理（成败看 602），false = 未受理（服务未启用/动词不在表）
bool trigger(Bio&, const SvcReq&);           // 调度触发点：同上，完成以 kTypeSvcDone 投 events
}
