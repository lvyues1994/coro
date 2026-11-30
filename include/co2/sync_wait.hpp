#pragma once

#include <condition_variable>
#include <mutex>
#include <type_traits>
#include <utility>

#include "co2/as_result.hpp"
#include "co2/contract.hpp"
#include "co2/coroutine.hpp"
#include "co2/coroutine_handle.hpp"
#include "co2/detail/late_init.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/task.hpp"

namespace co2 {
namespace detail {

struct SyncWaitState {
    std::mutex mutex;
    std::condition_variable wakeup;
    bool finished{};

    void markFinished() noexcept {
        // 在锁内通知：state 住在 syncWait 的栈上，等待线程一旦看到 finished
        // 就会销毁它。
        std::lock_guard<std::mutex> lock{mutex};
        finished = true;
        wakeup.notify_one();
    }

    void wait() {
        std::unique_lock<std::mutex> lock{mutex};
        wakeup.wait(lock, [this] { return finished; });
    }
};

// Task 的续体：一个手写的、不占堆的协程帧——被 resume 时标记完成并把控制交回 resumer。
// 标准布局，FrameHeader 是首成员，因此句柄地址就是帧地址。
struct SyncWaitCompletion {
    FrameHeader header;
    SyncWaitState* state;

    explicit SyncWaitCompletion(SyncWaitState& state_) noexcept
        : header{&noopDestroy, &complete, FrameState::suspended}, state{&state_} {}

    coroutine_handle<> handle() noexcept {
        return coroutine_handle<>::from_address(&header);
    }

    static FrameHeader* complete(FrameHeader* const header) {
        static_assert(std::is_standard_layout<SyncWaitCompletion>::value,
                      "the completion frame must stay standard-layout");
        reinterpret_cast<SyncWaitCompletion*>(header)->state->markFinished();
        return nullptr;
    }
};

} // namespace detail

// 在调用线程上阻塞直到 Task 完成。Task 在调用线程上内联启动；之后它在哪里运行由它自己
// 的 scheduleOn 决定，完成时通过对称转移唤醒等待线程。`token` 成为 Task 树的根
// stop_token（体内 CO2_AWAIT_SET(t, getStopToken()) 可见）。
//
// 返回值照 std::execution::sync_wait：结果放在 co2::optional 里，Task<void> 是
// co2::optional<co2::Unit>；空的 optional 表示已停止；Task 的异常在这里重抛。
//
// 与 sync_wait 一样，它就是阻塞：在 scheduler 的工作线程上调用会占住该线程，Task 若依赖
// 这个线程就会死锁。
template <class T>
detail::RootResult<T> syncWait(Task<T> task, stop_token token = {}) {
    CO2_CONTRACT_CHECK(task);
    detail::SyncWaitState state;
    detail::SyncWaitCompletion completion{state};
    detail::TaskAccess::start(task, completion.handle(), std::move(token));
    state.wait();
    return detail::TaskAccess::takeRootResult(task);
}

namespace detail {

template <class T>
optional<Result<T>> syncWaitTaskAsResult(Task<T>& task, stop_token token) {
    CO2_CONTRACT_CHECK(task);
    auto const frame = TaskAccess::frameOf(task);
    SyncWaitState state;
    SyncWaitCompletion completion{state};
    TaskAccess::start(task, completion.handle(), std::move(token));
    state.wait();
    return optional<Result<T>>(TaskAccess::takeOutcomeOf(frame));
}

} // namespace detail

// asResult(Task) 的同步等待：三种结果都作为值交给调用方，不抛异常。它直接读 Task 的
// 结果，不像下面的通用重载那样再包一层协程——禁用异常的工程里这是根上的主路径，不能
// 每次多分配一个帧。asResult 自己不会以已停止完成，所以返回的 optional 总是有值的；
// 保留 optional 是为了与其他根同形。左值与右值 Task 均走此路径（C++14 下同样支持 CopyOnly）。
template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>> wrapped, stop_token token = {}) {
    return ::co2::detail::syncWaitTaskAsResult(wrapped.awaitable, std::move(token));
}

template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>&>&& wrapped, stop_token token = {}) {
    return ::co2::detail::syncWaitTaskAsResult(wrapped.awaitable, std::move(token));
}

template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>&&>&& wrapped, stop_token token = {}) {
    Task<T> owned{std::move(wrapped.awaitable)};
    return ::co2::detail::syncWaitTaskAsResult(owned, std::move(token));
}

namespace detail {

template <class T> struct IsTask : std::false_type {};
template <class T> struct IsTask<Task<T>> : std::true_type {};

// awaitable 的 await_resume() 类型（非 void 时做 decay、拒绝数组引用，见 AwaitedValue；
// 不经过任何 await_transform）。
template <class Awaitable>
using AwaitResultOf = typename AwaitedValue<
    decltype(std::declval<AwaiterOf<Awaitable>&>().await_resume())>::type;

// 把任意 awaitable 包成 Task：syncWait(whenAll(...)) 这类用法多一个帧。左值 awaitable
// 以引用形式捕获，免去对 move-only 对象（如 JoinHandle）的拷贝。
template <class R, class Awaitable>
auto awaitableToTask(Awaitable awaitable)
    CO2_BEG((Task<R>), (awaitable), ResultStorage<R> result;) {
    CO2_AWAIT_SET(result, std::forward<Awaitable>(awaitable));
    CO2_RETURN(result.moveOrCopy());
}
CO2_END

template <class Awaitable>
auto awaitableToVoidTask(Awaitable awaitable) CO2_BEG(Task<void>, (awaitable)) {
    CO2_AWAIT(std::forward<Awaitable>(awaitable));
}
CO2_END

template <class R, class Awaitable>
Task<R> wrapAwaitable(Awaitable&& awaitable, std::false_type) {
    return ::co2::detail::awaitableToTask<R, Awaitable>(
        std::forward<Awaitable>(awaitable));
}

template <class R, class Awaitable>
Task<void> wrapAwaitable(Awaitable&& awaitable, std::true_type) {
    return ::co2::detail::awaitableToVoidTask<Awaitable>(
        std::forward<Awaitable>(awaitable));
}

#if CO2_CPLUSPLUS >= 201703L
template <class Awaited, class Awaiter> struct DirectEmplaceAwaiterRef {
    LateInit<Awaiter>* holder{};
    optional<Awaited>* destination{};

    explicit DirectEmplaceAwaiterRef(LateInit<Awaiter>* const holder_,
                                     optional<Awaited>* const destination_) noexcept
        : holder{holder_}, destination{destination_} {}

    DirectEmplaceAwaiterRef(DirectEmplaceAwaiterRef&& other) noexcept
        : holder{other.holder}, destination{other.destination} {
        other.holder = nullptr;
    }

    DirectEmplaceAwaiterRef(DirectEmplaceAwaiterRef const&) = delete;
    DirectEmplaceAwaiterRef& operator=(DirectEmplaceAwaiterRef const&) = delete;
    DirectEmplaceAwaiterRef& operator=(DirectEmplaceAwaiterRef&&) = delete;

    ~DirectEmplaceAwaiterRef() {
        if (holder != nullptr) holder->reset();
    }

    bool await_ready() { return static_cast<bool>(holder->get().await_ready()); }

    template <class Promise>
    auto await_suspend(coroutine_handle<Promise> const handle)
        -> decltype(std::declval<Awaiter&>().await_suspend(handle)) {
        return holder->get().await_suspend(handle);
    }

    template <class A = Awaiter>
    auto await_completion() -> decltype(std::declval<A&>().await_completion()) {
        return holder->get().await_completion();
    }

    void await_resume() {
        OptionalAccess::emplaceFrom(
            *destination,
            [this]() -> decltype(auto) { return holder->get().await_resume(); });
    }
};

template <class Awaitable,
          class Raw = typename std::remove_reference<Awaitable>::type,
          bool Borrow = std::is_lvalue_reference<Awaitable>::value>
struct SelectSyncWaitCapture {
    using type = Awaitable&&;
};

template <class Awaitable, class Raw>
struct SelectSyncWaitCapture<Awaitable, Raw, false> {
    using type = typename std::conditional<
        CanDirectConstructFrom<Raw, Awaitable&&>::value, Raw, Awaitable&&>::type;
};

template <class Awaited, class Awaitable, class Awaiter>
auto driveDirectEmplaceAwaitable(
    typename SelectSyncWaitCapture<Awaitable>::type awaitable,
    LateInit<Awaiter>& holder, optional<Awaited>& destination)
    CO2_BEG(Task<void>, (awaitable, holder, destination)) {
    holder.emplaceFrom([&]() -> decltype(auto) {
        return ::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable));
    });
    CO2_AWAIT((DirectEmplaceAwaiterRef<Awaited, Awaiter>{
        std::addressof(holder), std::addressof(destination)}));
}
CO2_END

template <class Awaited, class Awaitable>
RootResult<Awaited> syncWaitAwaitable(Awaitable&& awaitable, stop_token token,
                                      std::true_type) {
    return ::co2::syncWait(
        ::co2::detail::wrapAwaitable<Awaited>(std::forward<Awaitable>(awaitable),
                                              std::is_void<Awaited>{}),
        std::move(token));
}

template <class Awaited, class Awaitable>
optional<Awaited> syncWaitAwaitable(Awaitable&& awaitable, stop_token token,
                                    std::false_type) {
    return OptionalAccess::makeCustom<Awaited>([&](optional<Awaited>& destination) {
        using Awaiter = AwaiterOf<Awaitable>;
        LateInit<Awaiter> awaiter;
        auto driver = ::co2::detail::driveDirectEmplaceAwaitable<Awaited, Awaitable,
                                                                 Awaiter>(
            std::forward<Awaitable>(awaitable), awaiter, destination);
        static_cast<void>(::co2::syncWait(std::move(driver), std::move(token)));
    });
}
#endif

} // namespace detail

// 任意 awaitable 的同步等待：在一个临时 Task 里 co_await 它。C++17 起若结果类型不能整体移动
// （如 CopyOnly、不可移动对象、或同时含 CopyOnly 与 vector<unique_ptr> 的混合 tuple），将可移
// 动的右值 awaitable 一并移入驱动 Task<void>，在其恢复点把 await_resume() 直接构造进返回的
// optional 存储后再唤醒调用线程。
template <class Awaitable, class = typename std::enable_if<not detail::IsTask<
                               typename std::decay<Awaitable>::type>::value>::type>
detail::RootResult<detail::AwaitResultOf<Awaitable>> syncWait(Awaitable&& awaitable,
                                                              stop_token token = {}) {
    using Awaited = detail::AwaitResultOf<Awaitable>;
#if CO2_CPLUSPLUS >= 201703L
    constexpr bool relocatable =
        std::is_void<Awaited>::value || detail::CanMoveConstruct<Awaited>::value;
    return ::co2::detail::syncWaitAwaitable<Awaited>(
        std::forward<Awaitable>(awaitable), std::move(token),
        std::integral_constant<bool, relocatable>{});
#else
    return ::co2::syncWait(
        detail::wrapAwaitable<Awaited>(std::forward<Awaitable>(awaitable),
                                       std::is_void<Awaited>{}),
        std::move(token));
#endif
}

} // namespace co2
