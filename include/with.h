#pragma once

#include <cassert>
#include <concepts>
#include <exception>
#include <functional>
#include <initializer_list>
#include <tuple>
#include <type_traits>
#include <utility>

#include "disp.h"
#include "log.h"
#include "tmr.h"

enum class Outcome { kEnter, kReject };

struct Aspect {
    void*        state;
    Outcome    (*enter)(void*);
    void       (*exit)(void*);
    const char*  name;
    void*        subject = nullptr;
    bool         deferred = false;
};

struct HandlerRow {
    EventType type;
    std::function<void(const Event&)> fn;
};

namespace with_detail {

struct Guard {
    void* state;
    void (*exit_fn)(void*);
    explicit Guard(void* s, void (*e)(void*)) : state(s), exit_fn(e) {}
    ~Guard() noexcept(false) { if (exit_fn) exit_fn(state); }

    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

template <class F, class Enable = void> struct arg_of { using type = void; };

template <class R, class C, class A, class... As>
struct arg_of<R (C::*)(A, As...), void>       { using type = A; };
template <class R, class C, class A, class... As>
struct arg_of<R (C::*)(A, As...) const, void> { using type = A; };
template <class R, class A, class... As>
struct arg_of<R (*)(A, As...), void>          { using type = A; };

template <class F>
struct arg_of<F, std::void_t<decltype(&F::operator())>>
    : arg_of<decltype(&F::operator()), void> {};

template <class F, bool HasArg> struct body_result_impl;
template <class F> struct body_result_impl<F, true> {
    using Arg = typename arg_of<F>::type;
    static_assert(std::is_invocable_v<F&, std::remove_reference_t<Arg>&>,
                  "with: 本体按址收切面实参时形参类型须明写（不能用 auto）");
    using type = std::invoke_result_t<F&, std::remove_reference_t<Arg>&>;
};
template <class F> struct body_result_impl<F, false> {
    static_assert(std::is_invocable_v<F&>, "with: 本体不可无参调用");
    using type = std::invoke_result_t<F&>;
};
template <class F>
struct body_result : body_result_impl<F, !std::is_void_v<typename arg_of<F>::type>> {};

template <class R, class F>
R invoke_body(F& f, void* subject) {
    using Arg = typename arg_of<F>::type;
    if constexpr (std::is_void_v<Arg>) {
        if constexpr (std::is_void_v<R>) f();
        else return f();
    } else {
        using T = std::remove_reference_t<Arg>;
        assert(subject != nullptr && "with: 本体要收切面实参，但切面没给 subject");
        if constexpr (std::is_void_v<R>) f(*static_cast<T*>(subject));
        else return f(*static_cast<T*>(subject));
    }
}

template <class R>
R reject_result() {
    if constexpr (!std::is_void_v<R>) {
        static_assert(std::is_default_constructible_v<R>,
                      "with: 拒绝路径要求本体返回可值初始化的类型（或 void）");
        return R{};
    }
}

template <class R, class F>
R chain(F& f, void** psubject) {
    return invoke_body<R>(f, *psubject);
}

template <class R, class F, class A, class... As>
R chain(F& f, void** psubject, A& a, As&... as) {
    if (a.enter && a.enter(a.state) == Outcome::kReject)
        return reject_result<R>();
    if (a.subject) *psubject = a.subject;
    if (a.deferred) {
        if constexpr (sizeof...(As) != 0) {
            assert(false && "with: defer 必须是最内层切面（紧邻本体）");
            return reject_result<R>();
        } else {
            using Body = std::remove_reference_t<F>;
            static_assert(std::is_copy_constructible_v<Body>,
                          "with: defer 本体必须可拷贝（任务持有）");
            auto* dispatcher = static_cast<Dispatcher*>(a.state);
            Body body = f;
            void* subject = *psubject;
            disp::submit(*dispatcher, Task{[body = std::move(body), subject]() mutable {
                try {
                    invoke_body<R>(body, subject);
                } catch (...) {

                }
            }});
            return reject_result<R>();
        }
    }
    Guard g{a.state, a.exit};
    return chain<R, F, As...>(f, psubject, as...);
}

template <class Tup, std::size_t... Asp, std::size_t Body>
decltype(auto) invoke_all(Tup& tuple, std::index_sequence<Asp...>, std::index_sequence<Body>) {
    using FD = std::remove_reference_t<std::tuple_element_t<Body, Tup>>;
    using R  = typename body_result<FD>::type;
    void* subject = nullptr;
    return chain<R>(std::get<Body>(tuple), &subject, std::get<Asp>(tuple)...);
}

}

template <class... Ts>
decltype(auto) with(Ts&&... ts) {
    static_assert(sizeof...(Ts) >= 1, "with: 至少收一个本体（末位）");
    auto args = std::forward_as_tuple(std::forward<Ts>(ts)...);
    return with_detail::invoke_all(args,
        std::make_index_sequence<sizeof...(Ts) - 1>{},
        std::index_sequence<sizeof...(Ts) - 1>{});
}

inline bool with(const Event& ev, std::initializer_list<HandlerRow> table) {
    for (const auto& row : table)
        if (row.type == ev.type) { row.fn(ev); return true; }
    return false;
}

template <class R>
concept Stoppable = requires (const R& r) { { r.stopped() } -> std::convertible_to<bool>; };

template <class T>
concept Ledger = requires { typename T::entry_type; typename T::id_type; };

template <Stoppable R>
Aspect live(R& target) {
    return Aspect{
        &target,
        [](void* state) -> Outcome {
            return static_cast<R*>(state)->stopped() ? Outcome::kReject : Outcome::kEnter;
        },
        nullptr,
        "live",
    };
}

inline Aspect defer(Dispatcher& d) {
    return Aspect{&d, nullptr, nullptr, "defer", nullptr, true};
}

namespace with_detail {

template <class Entry>
concept ThField = requires (Entry& e) { e.th; };

template <class Tab>
void close_entry(Tab& tab, typename Tab::entry_type& entry, Timer* timer) {
    using Entry = typename Tab::entry_type;
    if constexpr (ThField<Entry>)
        if (timer && entry.th) { tmr::cancel(*timer, entry.th); entry.th = 0; }
    if (--entry.inflight <= 0) tab.erase(entry);
}

template <class Tab>
struct Ticket : Aspect {
    using Entry = typename Tab::entry_type;

    struct Ctx {
        Tab*            tab;
        Entry           entry;
        const OpPolicy* row;
        Timer*          timer;
        uint64_t        timeout_ns;
        Event           tpl;
        Aspect*         asp = nullptr;
        Entry*          reg = nullptr;
        int             ue = 0;
    } ctx;

    Ticket(Tab& tab, Entry entry, const OpPolicy& row, Timer* timer, uint64_t timeout_ns,
           Event tpl)
        : ctx{&tab, std::move(entry), &row, timer, timeout_ns, std::move(tpl), this} {
        state = &ctx;
        enter = &Ticket::enter_fn;
        exit  = &Ticket::exit_fn;
        name  = "ticket";
    }

    static Outcome enter_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        ctx.ue = std::uncaught_exceptions();
        if (ctx.entry.id == 0) ctx.entry.id = ctx.tab->alloc_id();
        ctx.entry.inflight = 1;
        ctx.reg = &ctx.tab->insert(std::move(ctx.entry));
        ctx.asp->subject = ctx.reg;
        if constexpr (ThField<Entry>) {
            if (ctx.timer && ctx.row->timeout_src != TimeoutSrc::kNone) {
                uint64_t timeout_ns =
                    ctx.row->timeout_src == TimeoutSrc::kSpec ? ctx.row->timeout_ns
                                                              : ctx.timeout_ns;
                ctx.reg->th = tmr::after(*ctx.timer, timeout_ns, ctx.tpl);
            }
        } else {
            assert(!ctx.timer || ctx.row->timeout_src == TimeoutSrc::kNone);
        }
        return Outcome::kEnter;
    }

    static void exit_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        if (std::uncaught_exceptions() > ctx.ue) {
            doll::log::markf("with", "ticket_fail", "kind=%d", int(ctx.row->kind));
            close(ctx);
        }
    }

    static void close(Ctx& ctx) { close_entry(*ctx.tab, *ctx.reg, ctx.timer); }
};

template <class Tab, class Key>
struct Settle : Aspect {
    using Entry = typename Tab::entry_type;

    struct Ctx {
        Tab*            tab;
        Key             key;
        const OpPolicy* row;
        Timer*          timer;
        Aspect*         asp = nullptr;
        Entry*          found = nullptr;
    } ctx;

    Settle(Tab& tab, Key key, const OpPolicy& row, Timer* timer)
        : ctx{&tab, std::move(key), &row, timer, this} {
        state = &ctx;
        enter = &Settle::enter_fn;
        exit  = &Settle::exit_fn;
        name  = "settle";
    }

    static Outcome enter_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        Entry* e = ctx.tab->find(ctx.key);
        if (e && is_cancelled(*e)) {
            close_entry(*ctx.tab, *e, ctx.timer);
            e = nullptr;
        }
        if (!e) {
            ctx.tab->late_drops++;
            doll::log::markf("with", "settle_late", "kind=%d", int(ctx.row->kind));
            return Outcome::kReject;
        }
        ctx.found = e;
        ctx.asp->subject = e;
        return Outcome::kEnter;
    }

    static void exit_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        close_entry(*ctx.tab, *ctx.found, ctx.timer);
    }

    static bool is_cancelled(const Entry& e) {
        if constexpr (requires { e.cancelled; }) return e.cancelled;
        else return false;
    }
};

class Backpressure : public Aspect {
    struct Ctx { Dispatcher* d; const Event* ev; } ctx;
public:
    Backpressure(Dispatcher& d, const Event& ev) : ctx{&d, &ev} {
        state = &ctx;
        enter = &Backpressure::enter_fn;
        exit  = nullptr;
        name  = "backpressure";
    }
    static Outcome enter_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        if (disp::should_drop(*ctx.ev, disp::queue_len(*ctx.d))) {
            doll::log::markf("with", "backpressure_drop", "type=%u qos=%d",
                             unsigned(ctx.ev->type),
                             int(ctx.ev->def ? ctx.ev->def->qos : Qos::kBlock));
            return Outcome::kReject;
        }
        return Outcome::kEnter;
    }
};

class Rearm : public Aspect {
    struct Ctx { Dispatcher* d; OpCtx op; } ctx;
public:
    Rearm(Dispatcher& d, const OpCtx& op) : ctx{&d, op} {
        state = &ctx;
        enter = nullptr;
        exit  = &Rearm::exit_fn;
        name  = "rearm";
    }
    static void exit_fn(void* state) {
        auto& ctx = *static_cast<Ctx*>(state);
        disp::submit_op(*ctx.d, ctx.op);
    }
};

}

template <Ledger Tab>
with_detail::Ticket<Tab> ticket(Tab& tab, typename Tab::entry_type entry, const OpPolicy& row,
                               Timer* timer, uint64_t timeout_ns, Event tpl) {
    return with_detail::Ticket<Tab>{tab, std::move(entry), row, timer, timeout_ns,
                                    std::move(tpl)};
}

template <Ledger Tab, class Key>
with_detail::Settle<Tab, std::remove_reference_t<Key>>
settle(Tab& tab, Key&& key, const OpPolicy& row, Timer* timer = nullptr) {
    return with_detail::Settle<Tab, std::remove_reference_t<Key>>{
        tab, std::forward<Key>(key), row, timer};
}

inline with_detail::Backpressure backpressure(Dispatcher& d, const Event& ev) {
    return with_detail::Backpressure{d, ev};
}

inline with_detail::Rearm rearm(Dispatcher& d, const OpCtx& op) {
    return with_detail::Rearm{d, op};
}
