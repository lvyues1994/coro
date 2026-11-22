// 回归护栏：历轮复审（codex 与人工）找到过的问题，各留一个最小场景钉住。各条的完整测试
// 仍在各自的测试文件里；这里只放最小的复现，好让下面两种特别的编译方式也跑到它们。
//
// 这份源文件编成三个可执行文件（见 CMakeLists.txt）：照常编译一份；GCC / Clang 下另以
// -fno-elide-constructors 编一份，C++14 允许不省略复制，临时对象的生存期问题只在这时
// 暴露；再以 -O0 编一份，引用绑定到只声明不定义的静态常量这类 ODR 使用，开了优化会被
// 内联掉，只有 -O0 才在链接时报出来。

// codex6#2 的护栏把 std::initializer_list 放进 Result：GCC 在库里放置构造它的地方提醒
// 底层数组不随之延长生存期。值用例让底层数组活过 Result。
#if defined(__GNUC__) && not defined(__clang__)
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>

#include "co2/as_result.hpp"
#include "co2/callback.hpp"
#include "co2/completion.hpp"
#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/move_only_function.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/dsl.hpp"
#include "co2/error.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/unstoppable.hpp"
#include "co2/when_all.hpp"

#if CO2_CPLUSPLUS >= 201703L
#include <any>
#endif

// 非作用域的错误码枚举（std::errc 之前的老式写法），给 Result 的枚举构造用。
namespace legacy_codes {
enum Code { timed_out = 110 };
inline std::error_code make_error_code(Code const code) noexcept {
    return std::error_code{static_cast<int>(code), std::generic_category()};
}
} // namespace legacy_codes

namespace std {
template <> struct is_error_code_enum<legacy_codes::Code> : true_type {};
} // namespace std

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

// codex3#2：取 awaiter 的库内函数。与库里的模板一样匹配，不限定地调用就有歧义。
template <class Awaitable> int getAwaiter(Awaitable&&) noexcept {
    ++calls;
    return 0;
}

template <class Awaitable, class Rank> int toAwaiter(Awaitable&&, Rank) noexcept {
    ++calls;
    return 0;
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
#if CO2_HAS_EXCEPTIONS
bool launchFailed = false;
int movesAfterFailure = 0;
#endif

// 析构抛出 42 的是 launchInner 里的临时对象；之后再搬它（包装移入帧时）就抛 7
// （codex5#1）：调用方必须收到 42，而不是被 7 覆盖。
struct Awaiter {
    Awaiter() noexcept : id{++constructed} {}
    Awaiter(Awaiter&&) noexcept(false) : id{copyId()} {}
    Awaiter(Awaiter const&) noexcept(false) : id{copyId()} {}
    Awaiter& operator=(Awaiter const&) = delete;
    ~Awaiter() noexcept(false) {
        ++destroyed;
#if CO2_HAS_EXCEPTIONS
        if (id == throwingId) {
            launchFailed = true;
            throw 42;
        }
#endif
    }
    static int copyId() {
#if CO2_HAS_EXCEPTIONS
        if (launchFailed) {
            ++movesAfterFailure;
            throw 7;
        }
#endif
        return ++constructed;
    }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
    int id;
};

struct Producer {
    Awaiter operator_co_await() && { return Awaiter{}; }
};

#if CO2_HAS_EXCEPTIONS
int thrownValue(co2::Error const& error) {
    try {
        std::rethrow_exception(error.exception());
    } catch (int const value) {
        return value;
    } catch (...) {
        return -1;
    }
}
#endif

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
    launchFailed = false;
    if (resultId > 1) {
        CHECK(result->hasError());
        CHECK(thrownValue(result->error()) == 42);
        CHECK(movesAfterFailure == 0);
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

// ---- codex5：元素构造好之后，同一完整表达式里的临时对象析构抛出 ----
//
// 除了隐式转换出的实参（上面的 Ticket），T 的复制 / 移动构造函数的默认实参也是这样的
// 临时对象：Tracked 的复制 / 移动构造带一个析构可能抛出的 Extra。容器必须照常销毁已经
// 构造好的元素：live 回到 0。没有异常时无从抛出，整组不参加。
//
// Extra 以 const& 接收（codex6#4）：按值的形参在 MS ABI 下由被调用方析构，Extra 的析构
// 就在这些 noexcept 构造函数里抛出，直接 terminate；Itanium ABI 下由调用方在完整表达式
// 末尾析构，测试才碰巧成立。绑定到引用形参的临时对象在两种 ABI 下都属于调用方的完整
// 表达式，与库里那些临时对象的处境一致。

#if CO2_HAS_EXCEPTIONS

namespace default_argument {

int live = 0;
int extraThrows = 0; // 第几个析构的 Extra 抛出（0 = 不抛）

struct Extra {
    Extra() noexcept {}
    Extra(Extra const&) noexcept = default;
    Extra& operator=(Extra const&) = delete;
    ~Extra() noexcept(false) {
        if (extraThrows != 0 and --extraThrows == 0) throw 43;
    }
};

struct Tracked {
    Tracked() noexcept { ++live; }
    Tracked(Tracked const&, Extra const& = {}) noexcept { ++live; }
    Tracked(Tracked&&, Extra const& = {}) noexcept { ++live; }
    Tracked& operator=(Tracked const&) = delete;
    ~Tracked() { --live; }
};

// 运行 action，它抛出的 int 在这里接住；返回接住的值（没有抛出时为 0）。
template <class Action> int thrownBy(Action action) {
    try {
        action();
    } catch (int const value) {
        return value;
    }
    return 0;
}

// awaiter 移进帧的 awaiter 槽：内联（小）、堆上（大）、堆上且超对齐三条路。槽从
// operator_co_await 交出的右值移动构造它，这时 Extra 才抛出。
template <std::size_t Size, std::size_t Align> struct alignas(Align) TrackedAwaiter {
    TrackedAwaiter() noexcept { ++live; }
    TrackedAwaiter(TrackedAwaiter&&, Extra const& = {}) noexcept { ++live; }
    TrackedAwaiter& operator=(TrackedAwaiter const&) = delete;
    ~TrackedAwaiter() { --live; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 1; }
    unsigned char bytes[Size];
};

template <class Awaiter> struct ArmsWhenAwaited {
    Awaiter&& operator_co_await() && noexcept {
        extraThrows = 1;
        return std::move(awaiter);
    }
    Awaiter awaiter;
};

template <class Awaiter> auto awaitsTracked() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(ArmsWhenAwaited<Awaiter>{});
    CO2_RETURN(1);
}
CO2_END

template <class Awaiter> bool awaitingCleansUp() {
    live = 0;
    auto const result = co2::syncWait(co2::asResult(awaitsTracked<Awaiter>()));
    return result.has_value() and result->hasError() and live == 0;
}

// 帧里的参数副本：按值形参的移动构造带 Extra，参数副本构造好之后它才抛出。
auto takesTracked(Tracked tracked) CO2_BEG(co2::Task<int>, (tracked)) {
    CO2_RETURN(1);
}
CO2_END

// 帧里的 promise：构造函数只接受 Ticket const&，参数副本是 Source，隐式转换出的 Ticket
// 在 promise 构造好之后才析构并抛出。
int livePromises = 0;

struct FromTicket {
    struct promise_type {
        promise_type(conversion_temporary::Ticket const&) noexcept { ++livePromises; }
        promise_type(promise_type const&) = delete;
        promise_type& operator=(promise_type const&) = delete;
        ~promise_type() { --livePromises; }
        FromTicket get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto takesSource(conversion_temporary::Source source) CO2_BEG(FromTicket, (source)) {
    CO2_RETURN();
}
CO2_END

// codex6#3：promise 只能默认构造（实参与它的构造函数对不上），默认构造函数的默认实参
// 是 Ticket，它在 promise 构造好之后才析构并抛出。
struct DefaultTicket {
    struct promise_type {
        promise_type(conversion_temporary::Ticket const& = conversion_temporary::Source{})
            noexcept {
            ++livePromises;
        }
        promise_type(promise_type const&) = delete;
        promise_type& operator=(promise_type const&) = delete;
        ~promise_type() { --livePromises; }
        DefaultTicket get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto takesNothing() CO2_BEG(DefaultTicket, ()) {
    CO2_RETURN();
}
CO2_END

auto takesAnInt(int number) CO2_BEG(DefaultTicket, (number)) {
    static_cast<void>(number);
    CO2_RETURN();
}
CO2_END

// 没有 _co2_construct_promise 的参数副本（手写的，不经宏）：constructPromiseFor 的另一个
// 重载默认构造 promise。
struct HandWrittenParams {};

// MoveOnlyFunction（CallbackAwaitable 用它存 initiate）内联存放的闭包：不超过三个指针、
// 移动不抛，复制构造带 Extra。（续体就地构造结果的那一处在 callback_tests：GCC 在
// -fno-elide-constructors -O2 下对 CallbackAwaitable 的临时对象报 maybe-uninitialized
// 误报，见 codex5 核验报告，所以不放进这个也以 -fno-elide-constructors 编译的文件。）
struct CopiedCallable {
    CopiedCallable() noexcept { ++live; }
    CopiedCallable(CopiedCallable const&, Extra const& = {}) noexcept { ++live; }
    CopiedCallable(CopiedCallable&&) noexcept { ++live; }
    CopiedCallable& operator=(CopiedCallable const&) = delete;
    ~CopiedCallable() { --live; }
    int operator()() const noexcept { return 1; }
};

} // namespace default_argument

#endif

void aThrowingTemporaryAfterConstructionLeavesNothingBehind() {
#if CO2_HAS_EXCEPTIONS
    using namespace default_argument;

    // codex5#2：optional 的转换、复制、移动构造。
    conversion_temporary::liveTargets = 0;
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              co2::optional<conversion_temporary::Target> const target{
                  conversion_temporary::Source{}};
          }) == 42);
    CHECK(conversion_temporary::liveTargets == 0);
    live = 0;
    {
        co2::optional<Tracked> source{Tracked{}};
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::optional<Tracked> const copy{source};
              }) == 43);
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::optional<Tracked> const moved{std::move(source)};
              }) == 43);
    }
    CHECK(live == 0);

    // codex5#5：Result 的值构造、复制、移动构造与赋值。
    live = 0;
    {
        Tracked value;
        // 形参的复制带的 Extra 在调用方的完整表达式末尾才析构，先析构的是函数体里移入
        // 存储的那个：抛出的是它。
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const result{value};
              }) == 43);
        co2::Result<Tracked> source{value};
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const copy{source};
              }) == 43);
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const moved{std::move(source)};
              }) == 43);
        auto target = co2::Result<Tracked>::stopped();
        CHECK(thrownBy([&] {
                  co2::Result<Tracked> other{value};
                  // 第 1 个 Extra 在形参 other 的移动构造函数里，第 2 个在赋值的函数体里。
                  extraThrows = 2;
                  target = std::move(other);
              }) == 43);
        CHECK(target.hasValue());
    }
    CHECK(live == 0);

    // codex5#6：ramp 里的参数副本与 promise。实参移入形参带的 Extra 在调用方的完整
    // 表达式末尾才析构，先析构的是帧里那个。
    live = 0;
    {
        Tracked argument;
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  static_cast<void>(takesTracked(std::move(argument)));
              }) == 43);
    }
    CHECK(live == 0);
    livePromises = 0;
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesSource(conversion_temporary::Source{});
          }) == 42);
    CHECK(livePromises == 0);

    // codex6#3：promise 的默认构造，三个入口。
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesNothing();
          }) == 42);
    CHECK(livePromises == 0);
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesAnInt(1);
          }) == 42);
    CHECK(livePromises == 0);
    CHECK(thrownBy([] {
              using Promise = DefaultTicket::promise_type;
              alignas(Promise) unsigned char storage[sizeof(Promise)];
              HandWrittenParams params;
              conversion_temporary::ticketThrows = true;
              static_cast<void>(co2::detail::constructPromiseFor<Promise>(
                  params, static_cast<void*>(storage), 0));
          }) == 42);
    CHECK(livePromises == 0);

    // codex5 扫描：ResultStorage 的移动构造、MoveOnlyFunction 的构造。
    live = 0;
    {
        co2::detail::ResultStorage<Tracked> source;
        source.emplace();
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::detail::ResultStorage<Tracked> const moved{std::move(source)};
              }) == 43);
    }
    CHECK(live == 0);
    {
        CopiedCallable callable;
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::detail::MoveOnlyFunction<int()> const function{callable};
              }) == 43);
    }
    CHECK(live == 0);

    // codex5#4：awaiter 槽的三条路。
    CHECK((awaitingCleansUp<TrackedAwaiter<8, alignof(void*)>>()));
    CHECK((awaitingCleansUp<TrackedAwaiter<1024, alignof(void*)>>()));
    CHECK((awaitingCleansUp<TrackedAwaiter<64, 4 * alignof(std::max_align_t)>>()));
#endif
}

// ---- 历轮：Result 的错误码枚举构造（第一轮 P1、codex2#4、codex3#8、codex4#1） ----
//
// 枚举一律构造出"错误"：T 是算术类型时不经整型转换变成值（第一轮 P1）；类内只声明、
// 不在类外定义的静态常量不被 odr-use（-O0 版在链接时把关）；非 const 位域能传
// （codex4#1）；T 只能由另一种值类别的枚举隐式构造时照常是错误（codex3#8）。

struct StatusConstants {
    static constexpr co2::Errc fallback = co2::Errc::unhandled_exception;
    static constexpr legacy_codes::Code legacyFallback = legacy_codes::timed_out;
};

struct PackedStatus {
    legacy_codes::Code code : 8;
};

struct FromRvalueCode {
    FromRvalueCode(co2::Errc&&) noexcept {} // 有意隐式
};

co2::Result<int> loadFallback() { return StatusConstants::fallback; }
co2::Result<long> loadLegacyFallback() { return StatusConstants::legacyFallback; }

void errorEnumsAlwaysMakeErrors() {
    co2::Result<int> const legacy = legacy_codes::timed_out;
    CHECK(legacy.hasError() and legacy.error().code() == legacy_codes::timed_out);
    CHECK(loadFallback().hasError());
    CHECK(loadLegacyFallback().hasError());

    PackedStatus packed{legacy_codes::timed_out};
    co2::Result<int> const fromBitField{packed.code};
    CHECK(fromBitField.hasError());

    auto lvalue = co2::Errc::unhandled_exception;
    co2::Result<FromRvalueCode> const fromLvalue{lvalue};
    CHECK(fromLvalue.hasError());
}

// ---- 历轮：optional 的赋值（codex2#3、codex2#6、codex3#1、codex3#9、codex4#2、codex4#4） ----

int optionalCopies = 0;

// 可由 int 直接构造，只能复制（删除了移动构造）。
struct CopyOnlyNumber {
    CopyOnlyNumber(int const number_) noexcept : number{number_} {} // 有意隐式
    CopyOnlyNumber(CopyOnlyNumber const& other) noexcept : number{other.number} {
        ++optionalCopies;
    }
    CopyOnlyNumber(CopyOnlyNumber&&) = delete;
    CopyOnlyNumber& operator=(CopyOnlyNumber const&) = delete;
    int number;
};

// root = **root->next：来源归目标的值所有，先销毁旧值就读到已经销毁的对象。
struct Link {
    int value;
    std::shared_ptr<co2::optional<Link>> next;
};

void optionalAssignmentsKeepTheirGuarantees() {
    // codex4#2：从别的类型赋值直接构造，不经替换对象，不复制。
    co2::optional<CopyOnlyNumber> number{1};
    optionalCopies = 0;
    number = 42;
    CHECK(number.has_value() and number->number == 42);
    CHECK(optionalCopies == 0);

    // codex3#1 / codex3#9：来源就是自己（只能复制的 T 也一样）。
    number = *number;
    CHECK(number.has_value() and number->number == 42);
    co2::optional<std::string> text{std::string(40, 'x')};
    text = *text;
    CHECK(text.has_value() and *text == std::string(40, 'x'));

    // codex2#6：来源归目标所有。
    co2::optional<Link> root{
        Link{1, std::make_shared<co2::optional<Link>>(Link{2, nullptr})}};
    root = **root->next;
    CHECK(root.has_value() and root->value == 2 and root->next == nullptr);

    // codex2#3：opt = {} 清空（标量也一样）。
    co2::optional<int> scalar{3};
    scalar = {};
    CHECK(not scalar.has_value());
    number = {};
    CHECK(not number.has_value());
}

#if CO2_HAS_EXCEPTIONS
// codex4#4：自移动时移动构造先改动来源再抛出，optional 仍有值（值已改动，见注释）。
struct ChangesThenThrows {
    explicit ChangesThenThrows(int const value_) noexcept : value{value_} {}
    ChangesThenThrows(ChangesThenThrows const&) = delete;
    ChangesThenThrows(ChangesThenThrows&& other) : value{other.value} {
        other.value = -1;
        throw 42;
    }
    ChangesThenThrows& operator=(ChangesThenThrows const&) = delete;
    int value;
};

void aThrowingSelfMoveKeepsTheOptionalEngaged() {
    co2::optional<ChangesThenThrows> changing;
    changing.emplace(3);
    try {
        changing = std::move(*changing);
    } catch (int) {
    }
    CHECK(changing.has_value());
}

// codex5#3：与目标无关、构造 T 时抛出的别的类型。std::string 能不抛地移动，所以先构造
// 替换对象：抛出时旧值原样保留。
struct ConvertsOrThrows {
    operator char const*() const { throw 44; } // 有意隐式
};

void aThrowingConversionKeepsTheOldValue() {
    co2::optional<std::string> text{std::string{"original"}};
    auto thrown = 0;
    try {
        text = ConvertsOrThrows{};
    } catch (int const value) {
        thrown = value;
    }
    CHECK(thrown == 44);
    CHECK(text.has_value() and *text == "original");
}
#endif

// ---- 历轮：等待（codex2#1、codex2#5、codex3#3、codex#8 / codex2#7） ----

// codex2#1：CO2_AWAIT 里的临时对象活到 await_ready 之后。awaiter 借用的就是
// implicit_suspend 里那个守卫。
auto awaitsABorrowingTemporary() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(implicit_suspend::Guarded{});
    CO2_RETURN(1);
}
CO2_END

int liveValues = 0;

struct CountedValue {
    explicit CountedValue(int const number_) noexcept : number{number_} { ++liveValues; }
    CountedValue(CountedValue const& other) noexcept : number{other.number} {
        ++liveValues;
    }
    CountedValue& operator=(CountedValue const&) = delete;
    ~CountedValue() { --liveValues; }
    int number;
};

auto returnsACountedValue(int const number) CO2_BEG(co2::Task<CountedValue>, (number)) {
    CO2_RETURN(CountedValue{number});
}
CO2_END

#if CO2_HAS_EXCEPTIONS
// codex2#5：CO2_RETURN 写入返回值之后，栈局部的析构抛出：返回值要先销毁再换成错误。
struct ThrowsOnDestruction {
    ThrowsOnDestruction() noexcept = default;
    ThrowsOnDestruction(ThrowsOnDestruction const&) = delete;
    ThrowsOnDestruction& operator=(ThrowsOnDestruction const&) = delete;
    ~ThrowsOnDestruction() noexcept(false) { throw 42; }
};

auto returnsThenALocalThrows() CO2_BEG(co2::Task<CountedValue>, ()) {
    {
        ThrowsOnDestruction const local{};
        static_cast<void>(local);
        CO2_RETURN(CountedValue{1});
    }
}
CO2_END

// codex#8 / codex2#7：发起阶段抛出的异常被 asResult 接成错误。
struct ThrowsWhenAsked {
    bool await_ready() const { throw 42; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 0; }
};
#endif

#if CO2_CPLUSPLUS >= 201703L
// codex3#3：删除了移动构造、只能复制的 awaiter 也能交给 asResult（C++17 起纯右值直接
// 初始化内层，搬进帧时用复制）。
struct CopyOnlyAwaiter {
    CopyOnlyAwaiter() noexcept = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter const&) noexcept = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter&&) = delete;
    CopyOnlyAwaiter& operator=(CopyOnlyAwaiter const&) = delete;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 9; }
};

struct MakesACopyOnlyAwaiter {
    CopyOnlyAwaiter operator_co_await() const noexcept { return {}; }
};
#endif

void awaitsKeepTheirGuarantees() {
    implicit_suspend::suspends = 0;
    CHECK(*co2::syncWait(awaitsABorrowingTemporary()) == 1);
    CHECK(implicit_suspend::suspends == 0);
    CHECK(implicit_suspend::alive == 0);

    // 值经过返回、存储、取出，不论省不省略复制，构造与析构都成对。
    liveValues = 0;
    {
        auto const value = co2::syncWait(returnsACountedValue(5));
        CHECK(value.has_value() and value->number == 5);
    }
    CHECK(liveValues == 0);
    {
        auto const wrapped = co2::syncWait(co2::asResult(returnsACountedValue(6)));
        CHECK(wrapped.has_value() and wrapped->hasValue());
        CHECK(wrapped->value().number == 6);
    }
    CHECK(liveValues == 0);

#if CO2_HAS_EXCEPTIONS
    auto failed = false;
    try {
        static_cast<void>(co2::syncWait(returnsThenALocalThrows()));
    } catch (int) {
        failed = true;
    }
    CHECK(failed);
    CHECK(liveValues == 0);

    auto const launch = co2::syncWait(co2::asResult(ThrowsWhenAsked{}));
    CHECK(launch.has_value() and launch->hasError());
#endif

#if CO2_CPLUSPLUS >= 201703L
    auto const copyOnly = co2::syncWait(co2::asResult(MakesACopyOnlyAwaiter{}));
    CHECK(copyOnly.has_value() and copyOnly->hasValue() and copyOnly->value() == 9);
#endif
}

// ---- codex6#1：宏引入的名字不改变用户名字的含义 ----
//
// 参数、帧局部与 awaitable 表达式里的类型取宏内部用的名字时，取到的必须是用户自己的
// 那个：在帧里构造参数副本的 lambda 曾以 _co2_at / _co2_built 为形参，同名的函数参数
// 被它遮蔽（读到构造标志 false、帧里的地址）；挂起点曾以 _co2_awaiter_type 为 awaiter
// 类型的别名、以 _co2_next / _co2_resumed 为 resume 目标看得见的局部。其余宏名字与用户名字
// 冲突时是编译错误（见 dsl.hpp 开头）。

struct ReadyValue {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};

struct _co2_awaiter_type {
    int value = 6;
};

int macroNameMarker = 7;

auto readsBuilt(int _co2_built) CO2_BEG(co2::Task<int>, (_co2_built)) {
    CO2_RETURN(_co2_built);
}
CO2_END

auto readsAt(void* _co2_at) CO2_BEG(co2::Task<int>, (_co2_at)) {
    CO2_RETURN(*static_cast<int*>(_co2_at));
}
CO2_END

auto readsOtherNames(int _co2_params, int _co2_outcome, int _co2_slot)
    CO2_BEG(co2::Task<int>, (_co2_params, _co2_outcome, _co2_slot)) {
    CO2_RETURN(_co2_params * 100 + _co2_outcome * 10 + _co2_slot);
}
CO2_END

auto resumesIntoNext() CO2_BEG(co2::Task<int>, (), int _co2_next{};) {
    CO2_AWAIT_SET(_co2_next, ReadyValue{5});
    CO2_RETURN(_co2_next);
}
CO2_END

template <class T> auto echoValue(T value) CO2_BEG(co2::Task<T>, (value)) {
    CO2_RETURN(value);
}
CO2_END

// awaitable 表达式里提到 _co2_next / _co2_resumed 时，decltype((expression)) 同样
// 取到用户的变量（68ac34a 曾把 _co2_next 声明在 finishUnlessValue 的 awaiter 之前，
// 模板推导出 FrameHeader* 导致断言失败）。
ReadyValue makeReady(int value) noexcept { return ReadyValue{value}; }

auto awaitsNextInExpression(int _co2_next)
    CO2_BEG(co2::Task<int>, (_co2_next), int r{}; int s{};) {
    CO2_AWAIT_SET(r, echoValue(_co2_next));
    CO2_AWAIT_SET(s, makeReady(_co2_next));
    CO2_RETURN(r + s);
}
CO2_END

auto awaitsResumedInExpression(int _co2_resumed)
    CO2_BEG(co2::Task<int>, (_co2_resumed), int r{};) {
    CO2_AWAIT_SET(r, echoValue(_co2_resumed));
    CO2_RETURN(r);
}
CO2_END

auto awaitsWithAwaiterTypeName() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, ReadyValue{_co2_awaiter_type{}.value});
    CO2_RETURN(got);
}
CO2_END

// 恢复点不给 awaiter 起名字：resume 目标取 _co2_resumed（帧局部或栈局部）时，赋值的
// 就是用户的变量。awaiter 能由它自己的 await_resume() 结果赋值时，遮蔽曾是静默的：结果
// 赋给了 awaiter 本身，用户的变量没变。
struct AssignableFromItsResult {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    AssignableFromItsResult await_resume() const noexcept { return {value + 1}; }
};

auto resumesIntoResumed() CO2_BEG(co2::Task<int>, (), int _co2_resumed{};) {
    CO2_AWAIT_SET(_co2_resumed, ReadyValue{8});
    CO2_RETURN(_co2_resumed);
}
CO2_END

auto resumesIntoAwaiter() CO2_BEG(co2::Task<int>, (), int _co2_awaiter{};) {
    CO2_AWAIT_SET(_co2_awaiter, ReadyValue{9});
    CO2_RETURN(_co2_awaiter);
}
CO2_END

auto resumesIntoAStackResumed() CO2_BEG(co2::Task<int>, ()) {
    {
        AssignableFromItsResult _co2_resumed;
        _co2_resumed.value = 0;
        CO2_AWAIT_SET(_co2_resumed, AssignableFromItsResult{10});
        CO2_RETURN(_co2_resumed.value);
    }
}
CO2_END

struct MacroNameMember {
    int offset = 30;
    auto readsBuilt(int _co2_built) const CO2_BEG_MEMBER(co2::Task<int>, (_co2_built)) {
        CO2_RETURN(self->offset + _co2_built);
    }
    CO2_END
};

// 函数式宏可以和参数同名。捕获引用、绑定 self 时应保持它们是标识符。
#define testMin(a, b) ((a) < (b) ? (a) : (b))
#define self(a, b) testMin(a, b)
struct MacroCapture {
    int offset = 2;
    auto add(int testMin) const CO2_BEG_MEMBER(co2::Task<int>, (testMin)) {
        CO2_RETURN(self->offset + testMin);
    }
    CO2_END
};
#undef self
#undef testMin

struct FriendReader {
    struct Ready {
        friend struct FriendReader;
      private:
        bool await_ready() const noexcept { return true; }
      public:
        void await_suspend(co2::coroutine_handle<>) const noexcept {}
        int await_resume() const noexcept { return 42; }
    };

    auto read() const CO2_BEG_MEMBER(co2::Task<int>, (), int value{};) {
        CO2_AWAIT_SET(value, Ready{});
        CO2_RETURN(value);
    }
    CO2_END
};

#if CO2_CPLUSPLUS >= 202002L
// 每次替换默认模板实参都可能产生新的闭包类型。在帧取回 awaiter 之前检查类型，
// 这样即使宏再次重复推导，测试也只报告类型不一致。
template <class Tag> struct TaggedReady : co2::suspend_never {
    TaggedReady() = default;
    template <class Other> TaggedReady(TaggedReady<Other> const&) noexcept {}
};
template <class Tag = decltype([] {})> TaggedReady<Tag> makeTaggedReady() { return {}; }

using TestFrameCore = co2::detail::FrameCore<co2::Task<void>::promise_type, int, int>;
struct TypeCheckingFrame : TestFrameCore {
    template <class T> static constexpr int typeId = 0;
    int const* storedType = nullptr;

    template <class T, class V> T& emplaceAwaiter(V&& value) {
        storedType = &typeId<T>;
        return TestFrameCore::emplaceAwaiter<T>(std::forward<V>(value));
    }
    template <class T> T& awaiter() {
        CHECK(storedType == &typeId<T>);
        return TestFrameCore::awaiter<T>();
    }
    CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702 4063)
    co2::detail::FrameHeader* run() {
        auto& _co2_context = *this;
        switch (suspendPoint) {
        case co2::detail::SuspendPoint{}:
            CO2_DETAIL_AWAIT_UNTRANSFORMED(static_cast<void>, makeTaggedReady(), __LINE__);
        }
        return nullptr;
    }
    CO2_DETAIL_MSVC_WARNING_POP
};
#endif

void macroNamesDoNotChangeTheMeaningOfUserNames() {
    CHECK(*co2::syncWait(readsBuilt(42)) == 42);
    CHECK(*co2::syncWait(readsAt(&macroNameMarker)) == 7);
    CHECK(*co2::syncWait(readsOtherNames(1, 2, 3)) == 123);
    CHECK(*co2::syncWait(resumesIntoNext()) == 5);
    CHECK(*co2::syncWait(awaitsNextInExpression(42)) == 84);
    CHECK(*co2::syncWait(awaitsResumedInExpression(43)) == 43);
    CHECK(*co2::syncWait(awaitsWithAwaiterTypeName()) == 6);
    CHECK(*co2::syncWait(resumesIntoResumed()) == 8);
    CHECK(*co2::syncWait(resumesIntoAwaiter()) == 9);
    CHECK(*co2::syncWait(resumesIntoAStackResumed()) == 11);
    MacroNameMember const member{};
    CHECK(*co2::syncWait(member.readsBuilt(12)) == 42);
    MacroCapture const capture{};
    CHECK(*co2::syncWait(capture.add(40)) == 42);
    FriendReader const reader{};
    CHECK(*co2::syncWait(reader.read()) == 42);
#if CO2_CPLUSPLUS >= 202002L
    TypeCheckingFrame frame{};
    CHECK(frame.run() == nullptr);
#endif
}

// 列表元素可从任意类型构造时，公开和内部的错误、停止、复制构造仍须保留状态。

struct AcceptsAnything {
    template <class U> AcceptsAnything(U const&) noexcept {}
};

struct ValueOrError {
    operator int() const;
    operator co2::Error() const;
};
static_assert(not std::is_constructible<co2::Result<int>, ValueOrError>::value,
              "conversions to a value and to an error must remain ambiguous");

template <class List> void checkResultOfAList() {
    using R = co2::Result<List>;
    CHECK(R::stopped().isStopped());
    CHECK(R(legacy_codes::timed_out).hasError());
    auto const code = std::make_error_code(std::errc::io_error);
    R const failed{co2::Error{code}};
    CHECK(failed.hasError() and failed.error().code() == code);
    CHECK(R{legacy_codes::timed_out}.hasError());
    R const copied{failed};
    CHECK(copied.hasError());
    R moved{R::stopped()};
    R const movedTo{std::move(moved)};
    CHECK(movedTo.isStopped());
    List const values{1, 2};
    R const success{values};
    CHECK(success.hasValue() and success.value().begin() == values.begin());
    CHECK(R{}.value().size() == 0U);
}

#if CO2_HAS_EXCEPTIONS
struct ThrowsAList {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    std::initializer_list<AcceptsAnything> await_resume() const { throw 44; }
};

auto asResultOfAList(bool& isError) CO2_BEG(co2::Task<void>, (isError),
    co2::Result<std::initializer_list<AcceptsAnything>> got{
        co2::Result<std::initializer_list<AcceptsAnything>>::stopped()};) {
    CO2_AWAIT_SET(got, co2::asResult(ThrowsAList{}));
    isError = got.hasError();
}
CO2_END

// asResult(Task) 的根取结果时同样构造 Result<T>（task.hpp）。
auto failsWithAList() CO2_BEG(co2::Task<std::initializer_list<AcceptsAnything>>, ()) {
    throw 45;
    CO2_RETURN(std::initializer_list<AcceptsAnything>{});
}
CO2_END
#endif

void resultsOfAListStayWhatTheyAre() {
    checkResultOfAList<std::initializer_list<AcceptsAnything>>();
    using Numbers = co2::Result<std::initializer_list<int>>;
    static_assert(not std::is_default_constructible<Numbers>::value,
                  "an empty list is a value, not a default constructor");
    CHECK((Numbers{1, 2}.value().size() == 2));
    CHECK(Numbers{{}}.value().size() == 1);
    using Codes = co2::Result<std::initializer_list<std::error_code>>;
    CHECK(Codes{std::make_error_code(std::errc::io_error)}.hasError());
#if CO2_CPLUSPLUS >= 201703L
    checkResultOfAList<std::initializer_list<std::any>>();
    std::initializer_list<int> const values{3, 4};
    co2::Result deduced(values);
    static_assert(std::is_same<decltype(deduced), Numbers>::value, "deduce list payload");
    CHECK(deduced.value().begin() == values.begin());
#endif
#if CO2_HAS_EXCEPTIONS
    auto isError = false;
    co2::syncWait(asResultOfAList(isError));
    CHECK(isError);
    auto const taskResult = co2::syncWait(co2::asResult(failsWithAList()));
    CHECK(taskResult.has_value() and taskResult->hasError());
#endif
}

// ---- codex6 扫描：库内部对用户类型的花括号初始化 ----
//
// 与 codex6#2 同一类：用户类型带"什么都能装"的 initializer_list 构造函数时，花括号初始化
// 选中它，而不是应当调用的那个构造函数。stop_callback 的回调（std::stop_callback 规定
// direct-non-list-initialization）与帧里 allocator 的转换（allocator 要求的 A(a)）。

bool callbackFromList = false;

struct ListCallback {
    bool fromList = false;
    ListCallback(std::initializer_list<AcceptsAnything>) noexcept : fromList{true} {}
    explicit ListCallback(int*) noexcept {}
    void operator()() const noexcept { callbackFromList = fromList; }
};

int allocatedWith = 0;
int deallocatedWith = 0;

template <class Value> struct ListAllocator {
    using value_type = Value;
    int resource;
    explicit ListAllocator(int id) noexcept : resource{id} {}
    ListAllocator(std::initializer_list<AcceptsAnything>) noexcept : resource{0} {}
    template <class U> ListAllocator(ListAllocator<U> const& other) noexcept
        : resource{other.resource} {}
    Value* allocate(std::size_t const count) {
        allocatedWith = resource;
        return static_cast<Value*>(::operator new(count * sizeof(Value)));
    }
    void deallocate(Value* const pointer, std::size_t) noexcept {
        deallocatedWith = resource;
        ::operator delete(pointer);
    }
    friend bool operator==(ListAllocator a, ListAllocator b) noexcept {
        return a.resource == b.resource;
    }
    friend bool operator!=(ListAllocator a, ListAllocator b) noexcept { return !(a == b); }
};

template <std::size_t Alignment> auto allocatesWithAList(ListAllocator<char> allocator)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, (), alignas(Alignment) char n{3};) {
    CO2_RETURN(n);
}
CO2_END

template <std::size_t Alignment> void checkFrameAllocator() {
    allocatedWith = deallocatedWith = -1;
    CHECK(*co2::syncWait(allocatesWithAList<Alignment>(ListAllocator<char>(42))) == 3);
    CHECK(allocatedWith == 42 and deallocatedWith == 42);
}

void libraryInitialisationOfUserTypesIsNotAList() {
    int marker = 0;
    co2::stop_source source;
    {
        co2::stop_callback<ListCallback> const callback{source.get_token(), &marker};
        source.request_stop();
    }
    CHECK(not callbackFromList);
    checkFrameAllocator<1>();
    checkFrameAllocator<2 * alignof(std::max_align_t)>();
}

// ---- codex6#5：被委托的默认构造函数是用户提供的 ----
//
// MoveOnlyFunction 的转换构造与 ResultStorage 的移动构造委托给默认构造函数（codex5
// 扫描）。委托是值初始化：默认构造函数不是用户提供的（= default）时，值初始化先把整个
// 对象清零，内联存储 / 值存储也被写一遍——GCC 多出 pxor 与写栈，ResultStorage 写满
// sizeof(T) 字节。指令数看不出来的地方用这个性质钉住：两者的存储字节数组没有默认成员
// 初始化式，所以"能默认初始化一个 const 对象"（new const T 合法）恰好等价于默认构造
// 函数是用户提供的。

template <class T, class = void> struct HasUserProvidedDefault : std::false_type {};
template <class T>
struct HasUserProvidedDefault<T, decltype(static_cast<void>(new const T))>
    : std::true_type {};

struct SixtyFourBytes {
    unsigned char bytes[64];
};

static_assert(HasUserProvidedDefault<co2::detail::MoveOnlyFunction<int()>>::value,
              "MoveOnlyFunction() must be user-provided: delegating to it must not zero "
              "the inline storage");
static_assert(HasUserProvidedDefault<co2::detail::ResultStorage<SixtyFourBytes>>::value,
              "ResultStorage() must be user-provided: delegating to it must not zero "
              "the value storage");

// ---- 帧分配器的重绑定与重建 ----

template <class T> struct TestAllocatorBase {
    using value_type = T;
    explicit TestAllocatorBase() noexcept = default;
    T* allocate(std::size_t n) { return std::allocator<T>{}.allocate(n); }
    void deallocate(T* p, std::size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }
};

template <class T, class U>
bool operator==(TestAllocatorBase<T> const&, TestAllocatorBase<U> const&) noexcept {
    return true;
}
template <class T, class U>
bool operator!=(TestAllocatorBase<T> const&, TestAllocatorBase<U> const&) noexcept {
    return false;
}

int allocatorDefaultConstructions = 0;
int allocatorRvalueRebinds = 0;

// 只有调用方传入的 char 分配器可默认构造，重绑定类型需要完整的帧。
template <class T, class AlwaysEqual = std::true_type,
          class NothrowDefault = std::true_type>
struct RebindOnlyAllocator : TestAllocatorBase<T> {
    static_assert(sizeof(T) > 0, "allocator needs its complete value type");
    using is_always_equal = AlwaysEqual;
    template <class U = T,
              class = typename std::enable_if<std::is_same<U, char>::value>::type>
    RebindOnlyAllocator() noexcept(NothrowDefault::value) {
        ++allocatorDefaultConstructions;
    }
    template <class U>
    RebindOnlyAllocator(RebindOnlyAllocator<U, AlwaysEqual, NothrowDefault> const&) noexcept {}
    template <class U>
    RebindOnlyAllocator(RebindOnlyAllocator<U, AlwaysEqual, NothrowDefault>&&) noexcept {
        ++allocatorRvalueRebinds;
    }
};

// C++17 起为聚合类型，空花括号会尝试用复制列表初始化调用基类的 explicit 构造。
template <class T> struct AggregateAllocator : TestAllocatorBase<T> {
    template <class U> operator AggregateAllocator<U>() const noexcept {
        return AggregateAllocator<U>();
    }
};

template <class A> auto frameWithAllocator(A allocator)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, ()) { CO2_RETURN(42); }
CO2_END

void releasingAFrameRebindsTheOriginalAllocator() {
    CHECK(co2::syncWait(frameWithAllocator(RebindOnlyAllocator<char>())) == 42);
    CHECK(co2::syncWait(frameWithAllocator(AggregateAllocator<char>())) == 42);

    // 任一条件不满足就保留分配器。只在调用处默认构造一次，释放时使用那一份的副本。
    allocatorDefaultConstructions = 0;
    using NotAlwaysEqual = RebindOnlyAllocator<char, std::false_type>;
    CHECK(co2::syncWait(frameWithAllocator(NotAlwaysEqual())) == 42);
    CHECK(allocatorDefaultConstructions == 1);
    allocatorDefaultConstructions = 0;
    using MayThrow = RebindOnlyAllocator<char, std::true_type, std::false_type>;
    CHECK(co2::syncWait(frameWithAllocator(MayThrow())) == 42);
    CHECK(allocatorDefaultConstructions == 1);
    CHECK(allocatorRvalueRebinds == 0);
}

// ---- F1：CoroutineFrame::create 中 Body 构造后的默认实参临时对象析构抛出 ----

#if CO2_HAS_EXCEPTIONS
namespace body_default_arg_throw {

int liveBodies = 0;

struct ThrowingDefault {
    ~ThrowingDefault() noexcept(false) { throw 91; }
};

struct EmptyParams {};

struct CountingPromise {
    co2::suspend_always initial_suspend() const noexcept { return {}; }
    co2::suspend_always final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() const noexcept {}
};

struct ThrowingDefaultBody {
    explicit ThrowingDefaultBody(EmptyParams&, ThrowingDefault const& = {}) noexcept {
        ++liveBodies;
    }
    ~ThrowingDefaultBody() { --liveBodies; }
    co2::detail::FrameHeader*
    operator()(co2::detail::FrameCore<CountingPromise, EmptyParams,
                                      ThrowingDefaultBody>&) noexcept {
        return nullptr;
    }
};

void aThrowingBodyDefaultArgumentStillDestroysBody() {
    using Frame = co2::detail::CoroutineFrame<CountingPromise, EmptyParams,
                                              ThrowingDefaultBody,
                                              co2::detail::DefaultFrameAllocator>;
    liveBodies = 0;
    co2::detail::ParamsSlot slot{};
    CountingPromise* promise = nullptr;
    auto caught = 0;
    auto makeParams = [&slot] {
        slot.built = (static_cast<void>(::new (slot.at) EmptyParams()), true);
    };
    try {
        (void)Frame::create(makeParams, slot, co2::detail::DefaultFrameAllocator{},
                            promise);
    } catch (int const value) {
        caught = value;
    }
    CHECK(caught == 91);
    CHECK(liveBodies == 0);
}

} // namespace body_default_arg_throw
#endif

// ---- F2：unstoppable 构造内层 awaiter 不选 initializer_list，也不受 ADL getAwaiter 劫持 ----

struct ListAwaiter {
    bool fromList = false;
    ListAwaiter() noexcept = default;
    ListAwaiter(ListAwaiter const&) noexcept = default;
    ListAwaiter(ListAwaiter&&) noexcept = default;
    ListAwaiter(std::initializer_list<AcceptsAnything>) noexcept : fromList{true} {}
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    bool await_resume() const noexcept { return fromList; }
};

auto awaitsUnstoppableListAwaiter() CO2_BEG(co2::Task<bool>, (), bool fromList = true;) {
    CO2_AWAIT_SET(fromList, co2::unstoppable(ListAwaiter{}));
    CO2_RETURN(fromList);
}
CO2_END

auto awaitsUnstoppableHijackReady() CO2_BEG(co2::Task<int>, (), hijack::Value got{0};) {
    CO2_AWAIT_SET(got, co2::unstoppable(hijack::Ready{}));
    CO2_RETURN(got.number);
}
CO2_END

void unstoppableAvoidsListInitialisationAndAdlGetAwaiter() {
    CHECK(not *co2::syncWait(awaitsUnstoppableListAwaiter()));
    auto const callsBefore = hijack::calls;
    CHECK(*co2::syncWait(awaitsUnstoppableHijackReady()) == 5);
    CHECK(hijack::calls == callsBefore);
}

// ---- F3：重载 / 删除 operator& 的自定义 promise ----

struct AddressProofTask {
    struct promise_type {
        promise_type() noexcept = default;
        void operator&() const = delete;
        AddressProofTask get_return_object() noexcept {
            return AddressProofTask{
                co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() const noexcept { return {}; }
        co2::suspend_always final_suspend() const noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
        int value = 0;
    };

    explicit AddressProofTask(co2::coroutine_handle<promise_type> const h) noexcept
        : handle{h} {}
    AddressProofTask(AddressProofTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    ~AddressProofTask() {
        if (handle) handle.destroy();
    }

    co2::coroutine_handle<promise_type> handle;
};

auto returnsWithDeletedAddressOf() CO2_BEG(AddressProofTask, ()) { CO2_RETURN(77); }
CO2_END

void fromPromiseIgnoresOverloadedOrDeletedAddressOf() {
    auto task = returnsWithDeletedAddressOf();
    task.handle.resume();
    CHECK(task.handle.done());
    CHECK(task.handle.promise().value == 77);
    auto const roundTrip =
        co2::coroutine_handle<AddressProofTask::promise_type>::from_promise(
            task.handle.promise());
    CHECK(roundTrip == task.handle);
}

// ---- F4：ResultStorage 与 syncWait 对 CopyOnly 及"复制不抛、移动会抛"类型的支持 ----

struct CopyOnlyValue {
    int number;
    explicit CopyOnlyValue(int const n) noexcept : number{n} {}
    CopyOnlyValue(CopyOnlyValue const&) noexcept = default;
    CopyOnlyValue(CopyOnlyValue&&) = delete;
    CopyOnlyValue& operator=(CopyOnlyValue const&) = delete;
};

struct CopyOnlyRefAwaiter {
    CopyOnlyValue value{63};
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    CopyOnlyValue const& await_resume() const noexcept { return value; }
};

int resultStorageThrowingMoves = 0;

struct CopyNoexceptMoveThrows {
    int number;
    explicit CopyNoexceptMoveThrows(int const n) noexcept : number{n} {}
    CopyNoexceptMoveThrows(CopyNoexceptMoveThrows const& other) noexcept
        : number{other.number} {}
    CopyNoexceptMoveThrows(CopyNoexceptMoveThrows&& other) noexcept(false)
        : number{other.number} {
        ++resultStorageThrowingMoves;
#if CO2_HAS_EXCEPTIONS
        throw 55;
#endif
    }
    CopyNoexceptMoveThrows& operator=(CopyNoexceptMoveThrows const&) = delete;
};

void resultStorageAndSyncWaitSupportCopyOnlyAndNothrowCopyCommit() {
    auto const synced = co2::syncWait(CopyOnlyRefAwaiter{});
    CHECK(synced.has_value() and synced->number == 63);

    resultStorageThrowingMoves = 0;
    co2::detail::ResultStorage<CopyNoexceptMoveThrows> storage;
    storage.emplace(1);
    CopyNoexceptMoveThrows const next{29};
    storage = next;
    CHECK(storage.hasValue() and storage.get().number == 29);
    CHECK(resultStorageThrowingMoves == 0);
}

struct CopyOnlyValueAwaiter : co2::suspend_never {
    CopyOnlyValue await_resume() const noexcept {
        CopyOnlyValue const value{64};
        return value;
    }
};

auto copyOnlyTask() CO2_BEG(co2::Task<CopyOnlyValue>, ()) { CO2_RETURN(65); }
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto awaitsCopyOnlyTask()
    CO2_BEG(co2::Task<int>, (), co2::detail::ResultStorage<CopyOnlyValue> result;) {
    CO2_AWAIT_SET(result, copyOnlyTask());
    CO2_RETURN(result.get().number);
}
CO2_END
#endif

void copyOnlyResultsReachTheirConsumers() {
    CHECK(co2::syncWait(copyOnlyTask())->number == 65);
    CHECK(co2::syncWait(CopyOnlyValueAwaiter{})->number == 64);

    co2::detail::ResultStorage<CopyOnlyValue> result;
    result.emplace(1);
    result = CopyOnlyValue{23};
    result = std::move(result.get());
    CHECK(result.get().number == 23);

#if CO2_CPLUSPLUS >= 201703L
    CopyOnlyValueAwaiter borrowed;
    CHECK(co2::syncWait(borrowed)->number == 64);
    CHECK(co2::syncWait(awaitsCopyOnlyTask()) == 65);
    auto const callback = co2::syncWait(co2::fromCallback<CopyOnlyValue>(
        [](co2::Continuation<CopyOnlyValue> done) { done(66); }));
    CHECK(callback->number == 66);
#endif
}

// ---- F5：Result<std::initializer_list<int>> 不对外暴露 std::reference_wrapper 构造 ----

static_assert(
    not std::is_convertible<
        std::reference_wrapper<std::initializer_list<int> const>,
        co2::Result<std::initializer_list<int>>>::value,
    "Result<initializer_list<E>> must not expose std::reference_wrapper as a public "
    "constructor");

} // namespace

int main() {
    aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter();
    implicitSuspendTemporariesLiveUntilTheFirstAwaitReady();
    asResultIgnoresSameNameFunctionsOfTheAwaiter();
    libraryCallsIgnoreSameNameFunctionsOfUserTypes();
    aThrowingConversionTemporaryLeavesTheValueOwned();
    aThrowingTemporaryAfterConstructionLeavesNothingBehind();
    errorEnumsAlwaysMakeErrors();
    optionalAssignmentsKeepTheirGuarantees();
#if CO2_HAS_EXCEPTIONS
    aThrowingSelfMoveKeepsTheOptionalEngaged();
    aThrowingConversionKeepsTheOldValue();
    body_default_arg_throw::aThrowingBodyDefaultArgumentStillDestroysBody();
#endif
    awaitsKeepTheirGuarantees();
    macroNamesDoNotChangeTheMeaningOfUserNames();
    resultsOfAListStayWhatTheyAre();
    libraryInitialisationOfUserTypesIsNotAList();
    releasingAFrameRebindsTheOriginalAllocator();
    unstoppableAvoidsListInitialisationAndAdlGetAwaiter();
    fromPromiseIgnoresOverloadedOrDeletedAddressOf();
    resultStorageAndSyncWaitSupportCopyOnlyAndNothrowCopyCommit();
    copyOnlyResultsReachTheirConsumers();
    std::cout << "regression guard tests passed\n";
}
