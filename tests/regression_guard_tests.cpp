// 回归护栏：历轮复审（codex 与人工）找到过的问题，各留一个最小场景钉住。
//
// 这份源文件编成三个可执行文件（见 CMakeLists.txt）：照常编译一份；GCC / Clang 下另以
// -fno-elide-constructors 编一份，C++14 允许不省略复制，临时对象的生存期问题只在这时
// 暴露；再以 -O0 编一份，引用绑定到只声明不定义的静态常量这类 ODR 使用，开了优化会被
// 内联掉，只有 -O0 才在链接时报出来。

#include <cstdlib>
#include <iostream>
#include <tuple>
#include <type_traits>

#include "co2/as_result.hpp"
#include "co2/completion.hpp"
#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/dsl.hpp"
#include "co2/optional.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/when_all.hpp"

// 劫持用的同名函数放在具名命名空间里（外部链接）：放进匿名命名空间，没被选中的那些会
// 报"未使用"。说明见下文 libraryCallsIgnoreSameNameFunctionsOfUserTypes。
namespace hijack {

int calls = 0;

struct Value {
    int number;
};

// 与 co2::detail::launderPointer 一样是模板：库若不限定地调用，帧、槽、结果存储里存着
// 本命名空间的类型时两者一样匹配，调用有歧义，编不过。
template <class T> T* launderPointer(T* const pointer) noexcept {
    ++calls;
    return pointer;
}

co2::optional<Value> syncWait(co2::Task<Value>, co2::stop_token = {}) {
    ++calls;
    return co2::nullopt;
}

std::tuple<Value> takeAsTuple(co2::Task<Value>&) {
    ++calls;
    return std::tuple<Value>{Value{-1}};
}

using ValueHandle = co2::coroutine_handle<co2::detail::TaskPromise<Value>>;

co2::stop_token stopTokenOf(ValueHandle) noexcept {
    ++calls;
    return co2::stop_token{};
}

struct Ready {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    Value await_resume() const noexcept { return Value{5}; }
};

auto leaf(int const number) CO2_BEG(co2::Task<Value>, (number)) {
    CO2_RETURN(Value{number});
}
CO2_END

auto both() CO2_BEG(co2::Task<Value>, (), std::tuple<Value, Value> got;) {
    CO2_AWAIT_SET(got, co2::whenAll(leaf(1), leaf(2)));
    CO2_RETURN(Value{std::get<0>(got).number * 10 + std::get<1>(got).number});
}
CO2_END

} // namespace hijack

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

// ---- codex4#3：asResult 启动内层时的临时对象 ----
//
// 不省略复制时，launchInner 里 getAwaiter 交出的纯右值先物化成临时对象，内层从它移动
// 构造。临时对象的析构抛出时内层已经构造好，必须照样析构。

namespace launch_temporary {

int constructed = 0;
int destroyed = 0;
int throwingId = 0;

struct Awaiter {
    Awaiter() noexcept : id{++constructed} {}
    Awaiter(Awaiter&&) noexcept : id{++constructed} {}
    Awaiter(Awaiter const&) noexcept : id{++constructed} {}
    Awaiter& operator=(Awaiter const&) = delete;
    ~Awaiter() noexcept(false) {
        ++destroyed;
#if CO2_HAS_EXCEPTIONS
        if (id == throwingId) throw 42;
#endif
    }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
    int id;
};

struct Producer {
    Awaiter operator_co_await() && { return Awaiter{}; }
};

} // namespace launch_temporary

void aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter() {
    using namespace launch_temporary;
    // 先量出 getAwaiter 交出的结果是第几个构造的 Awaiter：省略复制时就是第一个、直接
    // 成为内层，没有临时对象；否则它是 launchInner 里那个临时对象，让它的析构抛出。
    constructed = 0;
    destroyed = 0;
    {
        auto&& awaiter = co2::detail::getAwaiter(Producer{});
        static_cast<void>(awaiter);
        CHECK(constructed >= 1);
    }
    int const resultId = constructed;
    CHECK(destroyed == constructed);

    constructed = 0;
    destroyed = 0;
    throwingId = resultId > 1 ? resultId : 0;
    auto const result = co2::syncWait(co2::asResult(Producer{}));
    throwingId = 0;
    CHECK(result.has_value());
#if CO2_HAS_EXCEPTIONS
    if (resultId > 1) {
        CHECK(result->hasError());
    } else {
        CHECK(result->hasValue() and result->value() == 7);
    }
#else
    CHECK(result->hasValue() and result->value() == 7);
#endif
    CHECK(destroyed == constructed);
}

// ---- codex4#5：初始 / 最终挂起点的临时对象活到第一次 await_ready ----
//
// 与显式的 co_await 一样，initial_suspend() / final_suspend() 返回的临时对象要活到问完
// 就绪。这里的 awaiter 借用那个临时对象：它还活着就"已就绪"。原生 C++20 两处都不挂起。

namespace implicit_suspend {

int alive = 0;
int suspends = 0;

struct Guard {
    Guard() noexcept { ++alive; }
    Guard(Guard const&) noexcept { ++alive; }
    Guard& operator=(Guard const&) = delete;
    ~Guard() { --alive; }
};

struct ReadyWhileGuarded {
    bool await_ready() const noexcept { return alive > 0; }
    // 万一问就绪时临时对象已经没了：记一次，不挂起，免得帧留在挂起点上。
    bool await_suspend(co2::coroutine_handle<>) const noexcept {
        ++suspends;
        return false;
    }
    void await_resume() const noexcept {}
};

struct Guarded {
    ReadyWhileGuarded operator_co_await() const noexcept { return {}; }
    Guard guard;
};

struct NeverSuspend {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

template <class Initial, class Final> struct Fire {
    struct promise_type {
        Fire get_return_object() noexcept { return {}; }
        Initial initial_suspend() noexcept { return {}; }
        Final final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

template <class Initial, class Final>
auto fire(int& ran) CO2_BEG((Fire<Initial, Final>), (ran)) {
    ++ran;
    CO2_RETURN();
}
CO2_END

template <class Initial, class Final> void runsWithoutSuspending() {
    suspends = 0;
    auto ran = 0;
    fire<Initial, Final>(ran);
    CHECK(ran == 1);
    CHECK(suspends == 0);
    CHECK(alive == 0);
}

} // namespace implicit_suspend

void implicitSuspendTemporariesLiveUntilTheFirstAwaitReady() {
    using namespace implicit_suspend;
    runsWithoutSuspending<Guarded, NeverSuspend>();
    runsWithoutSuspending<NeverSuspend, Guarded>();
}

// ---- codex4#6：asResult 问完成方式时不经参数依赖查找 ----
//
// awaiter 所在命名空间里有与库内辅助函数同名、参数更匹配的函数时，库不能选中它。

namespace same_name {

struct Awaiter {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
};

// 比 co2::detail::completionOf(Awaiter&, std::false_type) 更匹配（非模板）。
co2::Completion completionOf(Awaiter&, std::false_type) noexcept {
    return co2::Completion::stopped();
}

} // namespace same_name

void asResultIgnoresSameNameFunctionsOfTheAwaiter() {
    same_name::Awaiter awaiter;
    CHECK(same_name::completionOf(awaiter, std::false_type{}).isStopped());
    auto const plain = co2::syncWait(same_name::Awaiter{});
    CHECK(plain.has_value() and *plain == 7);
    auto const wrapped = co2::syncWait(co2::asResult(same_name::Awaiter{}));
    CHECK(wrapped.has_value() and wrapped->hasValue() and wrapped->value() == 7);
}

// ---- codex4 全库扫描：库内调用一律不经参数依赖查找 ----
//
// 实参的类型带着使用者的类型（Task<Value>、Value*、TaskPromise<Value> 的句柄）时，参数
// 依赖查找会把 Value 所在命名空间也算进来。这里放几个与库内辅助函数同名、参数完全匹配
// 的非模板函数，它们比库里的函数模板更匹配；库若不限定地调用，就会选中它们。


void libraryCallsIgnoreSameNameFunctionsOfUserTypes() {
    hijack::calls = 0;
    auto const ready = co2::syncWait(hijack::Ready{});
    CHECK(ready.has_value() and ready->number == 5);
    auto const combined = co2::syncWait(hijack::both());
    CHECK(combined.has_value() and combined->number == 12);
    CHECK(hijack::calls == 0);
}

// ---- codex4 全库扫描：构造与状态标志在同一个完整表达式里 ----
//
// T 的构造函数要经隐式转换取实参时（Target(Ticket const&) 收到 Source），转换出的
// Ticket 临时对象在完整表达式末尾才析构。它的析构抛出时 Target 已经构造好，容器必须
// 记得它，之后照常析构。没有异常时无从抛出，整组不参加。

#if CO2_HAS_EXCEPTIONS

namespace conversion_temporary {

int liveTargets = 0;
bool ticketThrows = false;

struct Source {};

struct Ticket {
    Ticket(Source) noexcept {} // 有意隐式：经转换得到实参
    Ticket(Ticket const&) noexcept = default;
    Ticket& operator=(Ticket const&) = delete;
    ~Ticket() noexcept(false) {
        if (ticketThrows) {
            ticketThrows = false;
            throw 42;
        }
    }
};

struct Target {
    Target(Ticket const&) noexcept { ++liveTargets; } // 有意隐式
    Target(Target const&) noexcept { ++liveTargets; }
    Target& operator=(Target const&) = delete;
    ~Target() { --liveTargets; }
};

auto returnsAConvertedTarget() CO2_BEG(co2::Task<Target>, ()) {
    ticketThrows = true;
    CO2_RETURN(Source{});
}
CO2_END

} // namespace conversion_temporary

#endif

void aThrowingConversionTemporaryLeavesTheValueOwned() {
#if CO2_HAS_EXCEPTIONS
    using namespace conversion_temporary;
    liveTargets = 0;
    {
        co2::optional<Target> target;
        ticketThrows = true;
        try {
            target.emplace(Source{});
        } catch (int) {
        }
        CHECK(target.has_value());
        CHECK(liveTargets == 1);
    }
    CHECK(liveTargets == 0);

    {
        co2::detail::ResultStorage<Target> stored;
        ticketThrows = true;
        try {
            stored.emplace(Source{});
        } catch (int) {
        }
        CHECK(stored.hasValue());
    }
    CHECK(liveTargets == 0);

    // CO2_RETURN 里抛出：值已经写入，换成错误之前要先销毁它。
    auto failed = false;
    try {
        static_cast<void>(co2::syncWait(returnsAConvertedTarget()));
    } catch (int) {
        failed = true;
    }
    CHECK(failed);
    CHECK(liveTargets == 0);
#endif
}

} // namespace

int main() {
    aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter();
    implicitSuspendTemporariesLiveUntilTheFirstAwaitReady();
    asResultIgnoresSameNameFunctionsOfTheAwaiter();
    libraryCallsIgnoreSameNameFunctionsOfUserTypes();
    aThrowingConversionTemporaryLeavesTheValueOwned();
    std::cout << "regression guard tests passed\n";
}
