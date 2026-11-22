// 回归护栏：历轮复审（codex 与人工）找到过的问题，各留一个最小场景钉住。各条的完整测试
// 仍在各自的测试文件里；这里只放最小的复现，好让下面两种特别的编译方式也跑到它们。
//
// 这份源文件编成三个可执行文件（见 CMakeLists.txt）：照常编译一份；GCC / Clang 下另以
// -fno-elide-constructors 编一份，C++14 允许不省略复制，临时对象的生存期问题只在这时
// 暴露；再以 -O0 编一份，引用绑定到只声明不定义的静态常量这类 ODR 使用，开了优化会被
// 内联掉，只有 -O0 才在链接时报出来。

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
#include "co2/async_generator.hpp"
#include "co2/callback.hpp"
#include "co2/completion.hpp"
#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/move_only_function.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/dsl.hpp"
#include "co2/error.hpp"
#include "co2/generator.hpp"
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

struct ConstOnlyError {
    int id;
    operator co2::Error() const& noexcept {
        return co2::Error{std::make_error_code(std::errc::io_error)};
    }
    operator co2::Error() && = delete;
};

void resultsOfAListStayWhatTheyAre() {
    checkResultOfAList<std::initializer_list<AcceptsAnything>>();
    using Numbers = co2::Result<std::initializer_list<int>>;
    static_assert(not std::is_default_constructible<Numbers>::value,
                  "an empty list is a value, not a default constructor");
    CHECK((Numbers{1, 2}.value().size() == 2));
    CHECK(Numbers{{}}.value().size() == 1);
    CHECK(Numbers{}.value().size() == 0U);
    std::initializer_list<int> const pair{1, 2};
    Numbers const fromNamed{pair};
    CHECK(fromNamed.value().size() == 2U and *fromNamed.value().begin() == 1);
    using Codes = co2::Result<std::initializer_list<std::error_code>>;
    CHECK(Codes{std::make_error_code(std::errc::io_error)}.hasError());

    using ConstErrors = co2::Result<std::initializer_list<ConstOnlyError>>;
    ConstOnlyError const b1{11}, b2{22};
    CHECK(ConstErrors{b1}.hasError());
    static_assert(not std::is_constructible<ConstErrors, ConstOnlyError const&,
                                            ConstOnlyError const&>::value,
                  "bare multi-element list of const&-to-Error type is disabled");
    std::initializer_list<ConstOnlyError> const namedBad{b1, b2};
    ConstErrors const badValues{namedBad};
    CHECK(badValues.hasValue() and badValues.value().size() == 2U and
          badValues.value().begin()->id == 11 and
          (badValues.value().begin() + 1)->id == 22);
    CHECK(ConstErrors{}.value().size() == 0U);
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

    CopyNoexceptMoveThrows const initialTarget{10};
    CopyNoexceptMoveThrows const initialSource{31};
    co2::Result<CopyNoexceptMoveThrows> resultTarget{initialTarget};
    co2::Result<CopyNoexceptMoveThrows> const resultSource{initialSource};
    resultTarget = resultSource;
    CHECK(resultTarget.hasValue() and resultTarget.value().number == 31);
    CHECK(resultStorageThrowingMoves == 0);
}

struct CopyOnlyValueAwaiter : co2::suspend_never {
    CopyOnlyValue await_resume() const noexcept {
        CopyOnlyValue const value{64};
        return value;
    }
};

struct ScalarInClassConfig {
    // C++14 下无类外定义：Result<int> 必须按值接收标量，避免在 -O0 下绑定引用触发链接错误。
    static constexpr int limit = 42;
};

struct LvalueSensitiveCopyOnly {
    int kind;
    explicit LvalueSensitiveCopyOnly(int const k) noexcept : kind{k} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly&) noexcept : kind{1} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly const& other) noexcept
        : kind{other.kind == 0 ? 2 : other.kind} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly volatile&) noexcept : kind{3} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly const&&) noexcept : kind{4} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly volatile&&) noexcept : kind{5} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly&&) = delete;
};

struct MovableLvalueSensitive {
    int kind;
    explicit MovableLvalueSensitive(int const k) noexcept : kind{k} {}
    MovableLvalueSensitive(MovableLvalueSensitive&) noexcept : kind{1} {}
    MovableLvalueSensitive(MovableLvalueSensitive const&) noexcept : kind{2} {}
    MovableLvalueSensitive(MovableLvalueSensitive volatile&) noexcept : kind{3} {}
    MovableLvalueSensitive(MovableLvalueSensitive&& other) noexcept : kind{other.kind} {}
};

// awaiter 自身显式删除移动构造（而非仅在成员上删除）：C++14 -fno-elide-constructors 下
// unstoppable 必须原地直接构造内层、搬进帧时退回 const& 复制。
struct ExplicitDeletedMoveAwaiter {
    int value{63};
    ExplicitDeletedMoveAwaiter() = default;
    ExplicitDeletedMoveAwaiter(ExplicitDeletedMoveAwaiter const&) noexcept = default;
    ExplicitDeletedMoveAwaiter(ExplicitDeletedMoveAwaiter&&) = delete;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};

ExplicitDeletedMoveAwaiter const makeDeletedMoveAwaiter() noexcept { return {}; }

auto returnsMutableCopyOnly()
    CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, (), LvalueSensitiveCopyOnly item{0};) {
    CO2_RETURN(item);
}
CO2_END

auto returnsVolatileCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly volatile item{0};
    CO2_RETURN(item);
}
CO2_END

auto returnsConstRvalueCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly const item{0};
    CO2_RETURN(std::move(item));
}
CO2_END

auto returnsVolatileRvalueCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly volatile item{0};
    CO2_RETURN(std::move(item));
}
CO2_END

auto copyOnlyTask() CO2_BEG(co2::Task<CopyOnlyValue>, ()) {
    CO2_RETURN(CopyOnlyValue{65});
}
CO2_END

auto unstoppableCopyOnlyConst() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, co2::unstoppable(makeDeletedMoveAwaiter()));
    CO2_RETURN(got);
}
CO2_END

auto copyOnlyGenerator() CO2_BEG(co2::Generator<CopyOnlyValue const&>, ()) {
    CO2_YIELD(CopyOnlyValue{67});
}
CO2_END

auto copyOnlyValueGenerator() CO2_BEG(co2::Generator<CopyOnlyValue>, ()) {
    CO2_YIELD(CopyOnlyValue{68});
}
CO2_END

auto copyOnlyAsyncGenerator() CO2_BEG(co2::AsyncGenerator<CopyOnlyValue>, ()) {
    CO2_YIELD(CopyOnlyValue{69});
}
CO2_END

auto consumesCopyOnlyAsyncGen()
    CO2_BEG(co2::Task<int>, (), co2::AsyncGenerator<CopyOnlyValue> gen; bool has{};) {
    gen = copyOnlyAsyncGenerator();
    CO2_AWAIT_SET(has, gen.next());
    CHECK(has);
    CO2_RETURN(gen.value().number);
}
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto awaitsCopyOnlyTask()
    CO2_BEG(co2::Task<int>, (), co2::detail::ResultStorage<CopyOnlyValue> result;
            co2::optional<co2::Result<CopyOnlyValue>> wrapped;) {
    CO2_AWAIT_SET(result, copyOnlyTask());
    CO2_AWAIT_SET(wrapped, co2::asResult(copyOnlyTask()));
    CHECK(wrapped.has_value() and wrapped->hasValue());
    CO2_RETURN(result.get().number + wrapped->value().number);
}
CO2_END
#endif

void copyOnlyResultsReachTheirConsumers() {
    CHECK(co2::syncWait(copyOnlyTask())->number == 65);
    auto const asRes = co2::syncWait(co2::asResult(copyOnlyTask()));
    CHECK(asRes.has_value() and asRes->hasValue() and asRes->value().number == 65);
    CHECK(co2::syncWait(CopyOnlyValueAwaiter{})->number == 64);
    CHECK(co2::syncWait(unstoppableCopyOnlyConst()) == 63);
    CHECK(co2::Result<int>(ScalarInClassConfig::limit).value() == 42);
    int volatile volatileScalar = 19;
    CHECK(co2::Result<int>(volatileScalar).value() == 19);
    CHECK(co2::syncWait(returnsMutableCopyOnly())->kind == 1);
    CHECK(co2::syncWait(returnsVolatileCopyOnly())->kind == 3);
    CHECK(co2::syncWait(returnsConstRvalueCopyOnly())->kind == 4);
    CHECK(co2::syncWait(returnsVolatileRvalueCopyOnly())->kind == 5);

    MovableLvalueSensitive mutableMovable{0};
    MovableLvalueSensitive volatile volatileMovable{0};
    CHECK(co2::Result<MovableLvalueSensitive>{mutableMovable}.value().kind == 1);
    CHECK(co2::Result<MovableLvalueSensitive>{volatileMovable}.value().kind == 3);
    LvalueSensitiveCopyOnly mutableCopyOnly{0};
    LvalueSensitiveCopyOnly volatile volatileCopyOnly{0};
    CHECK(co2::Result<LvalueSensitiveCopyOnly>{mutableCopyOnly}.value().kind == 1);
    CHECK(co2::Result<LvalueSensitiveCopyOnly>{volatileCopyOnly}.value().kind == 3);

    auto refGen = copyOnlyGenerator();
    auto refIt = refGen.begin();
    CHECK(refIt != refGen.end() and (*refIt).number == 67);
    auto valGen = copyOnlyValueGenerator();
    auto valIt = valGen.begin();
    CHECK(valIt != valGen.end() and (*valIt).number == 68);
    CHECK(co2::syncWait(consumesCopyOnlyAsyncGen()) == 69);

    co2::detail::ResultStorage<CopyOnlyValue> result;
    result.emplace(1);
    result = CopyOnlyValue{23};
    result = std::move(result.get());
    CHECK(result.get().number == 23);

#if CO2_CPLUSPLUS >= 201703L
    CopyOnlyValueAwaiter borrowed;
    CHECK(co2::syncWait(borrowed)->number == 64);
    CHECK(co2::syncWait(awaitsCopyOnlyTask()) == 130);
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

// ---- F6：explicit 移动构造参数与包装器的直接初始化（不退化为复制） ----

struct ExplicitMoveOnly {
    int number;
    explicit ExplicitMoveOnly(int const n) noexcept : number{n} {}
    explicit ExplicitMoveOnly(ExplicitMoveOnly&& other) noexcept : number{other.number} {
        other.number = -1;
    }
    ExplicitMoveOnly(ExplicitMoveOnly const&) = delete;
};

int explicitMoveCopies = 0;

struct ExplicitMoveImplicitCopy {
    int number;
    explicit ExplicitMoveImplicitCopy(int const n) noexcept : number{n} {}
    explicit ExplicitMoveImplicitCopy(ExplicitMoveImplicitCopy&& other) noexcept
        : number{other.number} {
        other.number = -1;
    }
    ExplicitMoveImplicitCopy(ExplicitMoveImplicitCopy const& other) noexcept
        : number{other.number} {
        ++explicitMoveCopies;
    }
};

int liveCountedReadies = 0;

struct CountedReady {
    CountedReady() noexcept { ++liveCountedReadies; }
    CountedReady(CountedReady const&) noexcept { ++liveCountedReadies; }
    ~CountedReady() { --liveCountedReadies; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 11; }
};

struct ExplicitMoveInitiate {
    int number;
    explicit ExplicitMoveInitiate(int const n) noexcept : number{n} {}
    explicit ExplicitMoveInitiate(ExplicitMoveInitiate&& other) noexcept
        : number{other.number} {}
    ExplicitMoveInitiate(ExplicitMoveInitiate const&) = delete;
    void operator()(co2::Continuation<int> done) const { done(number); }
};

auto capturesExplicitMove(ExplicitMoveImplicitCopy tracked)
    CO2_BEG(co2::Task<int>, (tracked), int c{};) {
    CO2_AWAIT_SET(c, co2::fromCallback<int>(ExplicitMoveInitiate{30}));
    CO2_RETURN(tracked.number + c);
}
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto capturesExplicitMoveOnly(ExplicitMoveOnly only)
    CO2_BEG(co2::Task<int>, (only)) {
    CO2_RETURN(only.number);
}
CO2_END
#endif

auto takesConstByValue(std::string const text, int const extra)
    CO2_BEG(co2::Task<int>, (text, extra)) {
    CO2_RETURN(static_cast<int>(text.size()) + extra);
}
CO2_END

auto returnsChar32Literal() CO2_BEG(co2::Task<char32_t>, ()) {
    CO2_RETURN(U'雪');
}
CO2_END

co2::AsResult<co2::suspend_never> defaultBraceAsResult() { return {}; }
co2::AsResult<co2::suspend_never> singleBraceAsResult() {
    return {co2::suspend_never{}};
}
co2::Unstoppable<co2::suspend_never> defaultBraceUnstoppable() { return {}; }
co2::Unstoppable<co2::suspend_never> singleBraceUnstoppable() {
    return {co2::suspend_never{}};
}

void explicitMoveParametersAndWrappersDirectInitialise() {
    ExplicitMoveImplicitCopy const source{5};
    explicitMoveCopies = 0;
    // 调用处按值传参复制 1 次；CO2_BEG 搬进帧必须走 explicit 移动构造（0 次额外复制）。
    auto const total = co2::syncWait(capturesExplicitMove(source));
    CHECK(total == 35);
    CHECK(explicitMoveCopies == 1);
    CHECK(co2::syncWait(takesConstByValue(std::string{"hello"}, 7)) == 12);
    auto const snow = co2::syncWait(returnsChar32Literal());
    CHECK(snow == 0x96EAU);
    CHECK(co2::syncWait(defaultBraceAsResult())->hasValue());
    CHECK(co2::syncWait(singleBraceAsResult())->hasValue());
    CHECK(co2::syncWait(defaultBraceUnstoppable()).has_value());
    CHECK(co2::syncWait(singleBraceUnstoppable()).has_value());
    liveCountedReadies = 0;
    {
        co2::AsResult<CountedReady const&> asResultRef{CountedReady{}};
        co2::Unstoppable<CountedReady const&> unstoppableRef{CountedReady{}};
        CHECK(liveCountedReadies == 2);
        CHECK(co2::syncWait(std::move(asResultRef))->value() == 11);
        CHECK(co2::syncWait(std::move(unstoppableRef)) == 11);
        CHECK(liveCountedReadies == 2);
    }
    CHECK(liveCountedReadies == 0);
#if CO2_CPLUSPLUS >= 202002L
    co2::AsResult<co2::suspend_never> const designatedAsResult{
        .awaitable = co2::suspend_never{}};
    co2::Unstoppable<co2::suspend_never> const designatedUnstoppable{
        .awaitable = co2::suspend_never{}};
    static_cast<void>(designatedAsResult);
    static_cast<void>(designatedUnstoppable);
#endif
#if CO2_CPLUSPLUS >= 201703L
    CHECK(co2::syncWait(capturesExplicitMoveOnly(ExplicitMoveOnly{4})) == 4);
#endif
}

// ---- F7：elements_of 的成员优先于 ADL、非默认构造、异型哨兵与 C++17 CopyOnly 迭代器 ----

namespace adl_only_range {

struct Range {
    int data[3];
};

int const* begin(Range const& r) noexcept { return r.data; }
int const* end(Range const& r) noexcept { return r.data + 3; }

} // namespace adl_only_range

struct MemberOnlySentinel {
    int const* finish;
};

struct MemberOnlyIter {
    int const* ptr;
    MemberOnlyIter() = delete;
    explicit MemberOnlyIter(int const* const p) noexcept : ptr{p} {}
    MemberOnlyIter(MemberOnlyIter const&) noexcept = default;
    MemberOnlyIter& operator=(MemberOnlyIter const&) = delete;
    int const& operator*() const noexcept { return *ptr; }
    MemberOnlyIter& operator++() noexcept {
        ++ptr;
        return *this;
    }
    friend bool operator!=(MemberOnlyIter const& it, MemberOnlySentinel const s) noexcept {
        return it.ptr != s.finish;
    }
};

struct MemberNonDefaultSentinelRange {
    int data[3];
    MemberOnlyIter begin() const noexcept { return MemberOnlyIter{data}; }
    MemberOnlySentinel end() const noexcept { return MemberOnlySentinel{data + 3}; }
};

} // namespace

namespace dual_member_and_adl {

struct Range {
    int memberData[3]{10, 20, 30};
    int adlData[2]{25, 25};
    int const* begin() const noexcept { return memberData; }
    int const* end() const noexcept { return memberData + 3; }
};

inline int const* begin(Range const& r) noexcept { return r.adlData; }
inline int const* end(Range const& r) noexcept { return r.adlData + 2; }

} // namespace dual_member_and_adl

namespace member_begin_only_with_adl {

// 成员起点与自由起点指向同一数组的不同下标：若混搭成员起点（shared + 0）与自由终点（shared + 3）
// 会得出 60；成对选用自由 begin/end（shared + 1 .. shared + 3）才得出 50。
struct Range {
    int shared[3]{10, 25, 25};
    int const* begin() const noexcept { return shared; }
};

inline int const* begin(Range const& r) noexcept { return r.shared + 1; }
inline int const* end(Range const& r) noexcept { return r.shared + 3; }

} // namespace member_begin_only_with_adl

namespace invalid_member_begin_with_adl {

struct Range {
    int shared[2]{25, 25};
    int begin() const noexcept { return 0; }
    int end() const noexcept { return 0; }
};

inline int const* begin(Range const& r) noexcept { return r.shared; }
inline int const* end(Range const& r) noexcept { return r.shared + 2; }

} // namespace invalid_member_begin_with_adl

namespace poisoned_auto_adl {

struct Item {
    int value;
};

struct MemberRange {
    int values[3]{7, 8, 9};
    int const* begin() const noexcept { return values; }
    int const* end() const noexcept { return values + 3; }
};

// 带返回类型推导的泛型自由函数：函数体对 Item[3] 与 MemberRange 均不成立。数组与成对成员
// 路径不得实例化它。
template <class X> auto begin(X& x) { return x.onlyForAnotherRangeBegin(); }
template <class X> auto end(X& x) { return x.onlyForAnotherRangeEnd(); }

} // namespace poisoned_auto_adl

namespace {

#if CO2_CPLUSPLUS >= 201703L
struct CopyOnlyIter {
    int const* ptr{};
    CopyOnlyIter() noexcept = default;
    explicit CopyOnlyIter(int const* const p) noexcept : ptr{p} {}
    CopyOnlyIter(CopyOnlyIter const&) noexcept = default;
    CopyOnlyIter(CopyOnlyIter&&) = delete;
    CopyOnlyIter& operator=(CopyOnlyIter const&) noexcept = default;
    int const& operator*() const noexcept { return *ptr; }
    CopyOnlyIter& operator++() noexcept {
        ++ptr;
        return *this;
    }
    friend bool operator!=(CopyOnlyIter const& a, CopyOnlyIter const& b) noexcept {
        return a.ptr != b.ptr;
    }
};

struct CopyOnlyIterRange {
    int data[3];
    CopyOnlyIter begin() const noexcept { return CopyOnlyIter{data}; }
    CopyOnlyIter end() const noexcept { return CopyOnlyIter{data + 3}; }
};
#endif

template <class R>
auto yieldsAnyRange(R const& range) CO2_BEG(co2::Generator<int const&>, (range)) {
    CO2_YIELD(co2::elements_of(range));
}
CO2_END

void elementsOfFindsAdlBeginAndSupportsNonDefaultSentinelIterators() {
    adl_only_range::Range const adlOnly{{10, 20, 30}};
    int sum = 0;
    for (int const x : yieldsAnyRange(adlOnly)) sum += x;
    CHECK(sum == 60);

    MemberNonDefaultSentinelRange const memberSentinel{{1, 2, 3}};
    sum = 0;
    for (int const x : yieldsAnyRange(memberSentinel)) sum += x;
    CHECK(sum == 6);

    dual_member_and_adl::Range const dual{};
    sum = 0;
    for (int const x : yieldsAnyRange(dual)) sum += x;
    CHECK(sum == 60);

    member_begin_only_with_adl::Range const beginOnly{};
    sum = 0;
    for (int const x : yieldsAnyRange(beginOnly)) sum += x;
    CHECK(sum == 50);

    invalid_member_begin_with_adl::Range const invalidMember{};
    sum = 0;
    for (int const x : yieldsAnyRange(invalidMember)) sum += x;
    CHECK(sum == 50);

    poisoned_auto_adl::MemberRange const poisonedMember{};
    sum = 0;
    for (int const x : yieldsAnyRange(poisonedMember)) sum += x;
    CHECK(sum == 24);

    poisoned_auto_adl::Item const poisonedArray[3]{{2}, {3}, {4}};
    auto yieldsItemArray = [](poisoned_auto_adl::Item const (&arr)[3])
        CO2_BEG(co2::Generator<poisoned_auto_adl::Item const&>, (arr)) {
        CO2_YIELD(co2::elements_of(arr));
    }
    CO2_END;
    sum = 0;
    for (auto const& item : yieldsItemArray(poisonedArray)) sum += item.value;
    CHECK(sum == 9);

#if CO2_CPLUSPLUS >= 201703L
    CopyOnlyIterRange const copyOnlyIter{{4, 5, 6}};
    sum = 0;
    for (int const x : yieldsAnyRange(copyOnlyIter)) sum += x;
    CHECK(sum == 15);
#endif
}

// ---- F8：optional 条件 explicit、SFINAE 比较、派生类别名与 ResultStorage 自有移动 ----

struct ExplicitNumber {
    int value;
    explicit ExplicitNumber(int const v) noexcept : value{v} {}
};

struct ImplicitNumber {
    int value;
    ImplicitNumber(int const v) noexcept : value{v} {}
};

int pickOptionalOverload(co2::optional<ExplicitNumber>) noexcept { return 1; }
int pickOptionalOverload(co2::optional<ImplicitNumber>) noexcept { return 2; }

static_assert(not std::is_convertible<int, co2::optional<ExplicitNumber>>::value,
              "optional(U&&) must be explicit when T(U) is explicit");
static_assert(std::is_constructible<co2::optional<ExplicitNumber>, int>::value,
              "optional(U&&) must remain direct-constructible when T(U) is explicit");

template <class A, class B, class = void> struct CanCompareEqual : std::false_type {};
template <class A, class B>
struct CanCompareEqual<
    A, B, decltype(static_cast<void>(std::declval<A const&>() == std::declval<B const&>()))>
    : std::true_type {};

static_assert(not CanCompareEqual<co2::optional<co2::Task<int>>,
                                  co2::optional<co2::Task<int>>>::value,
              "optional operator== must SFINAE away when T is not equality-comparable");
static_assert(not CanCompareEqual<co2::optional<co2::Task<int>>, int>::value,
              "optional value operator== must SFINAE away when T == U is ill-formed");

struct BasePayload {
    int tag;
    explicit BasePayload(int const t) noexcept : tag{t} {}
    BasePayload(BasePayload const&) noexcept = default;
    virtual ~BasePayload() = default;
};

struct DerivedPayload;
struct BaseOwner {
    int tag;
    std::shared_ptr<DerivedPayload> child;
    explicit BaseOwner(int const t, std::shared_ptr<DerivedPayload> c = {}) noexcept
        : tag{t}, child{std::move(c)} {}
    BaseOwner(BaseOwner const&) noexcept = default;
};

struct DerivedPayload : BaseOwner {
    explicit DerivedPayload(int const t) noexcept : BaseOwner{t} {}
};

struct StorageTree {
    int id;
    std::unique_ptr<co2::detail::ResultStorage<StorageTree>> next;
    explicit StorageTree(int const i) noexcept : id{i} {}
    StorageTree(StorageTree&&) noexcept = default;
};

struct IncompleteSource;

struct AcceptsIncomplete {
    int value;
    explicit AcceptsIncomplete(int const v) noexcept : value{v} {}
    AcceptsIncomplete(IncompleteSource const& src) noexcept;
};

void assignFromIncompleteSource(co2::optional<AcceptsIncomplete>& target,
                                IncompleteSource const& src) {
    target = src;
}

struct IncompleteSource {
    int number;
};

AcceptsIncomplete::AcceptsIncomplete(IncompleteSource const& src) noexcept
    : value{src.number} {}

struct IncompleteDerived;

struct BaseOwningIncompleteDerived {
    int value;
    std::shared_ptr<void> ownedChild;
    explicit BaseOwningIncompleteDerived(int const v,
                                         std::shared_ptr<void> c = {}) noexcept
        : value{v}, ownedChild{std::move(c)} {}
    BaseOwningIncompleteDerived(BaseOwningIncompleteDerived const&) noexcept = default;
    BaseOwningIncompleteDerived(IncompleteDerived const& child) noexcept;
};

// 赋值点只看得见 IncompleteDerived 的前置声明：optional 仍须先构造替换值再销毁旧载荷，
// 否则 ownedChild 先释放会让下面构造函数读到已析构的子对象。
void assignIncompleteOwnedChild(co2::optional<BaseOwningIncompleteDerived>& owner,
                                IncompleteDerived const& child) {
    owner = child;
}

struct IncompleteDerived : BaseOwningIncompleteDerived {
    bool alive{true};
    explicit IncompleteDerived(int const v) noexcept : BaseOwningIncompleteDerived{v} {}
    ~IncompleteDerived() { alive = false; }
};

BaseOwningIncompleteDerived::BaseOwningIncompleteDerived(
    IncompleteDerived const& child) noexcept
    : value{child.alive ? child.value : -1} {}

struct UnrelatedIncomplete;

struct ThrowingMoveFromUnrelated {
    int value;
    explicit ThrowingMoveFromUnrelated(int const v) noexcept : value{v} {}
    ThrowingMoveFromUnrelated(UnrelatedIncomplete const& src) noexcept;
    ThrowingMoveFromUnrelated(ThrowingMoveFromUnrelated const&) = delete;
    ThrowingMoveFromUnrelated(ThrowingMoveFromUnrelated&& other) noexcept(false)
        : value{other.value} {
#if CO2_HAS_EXCEPTIONS
        throw 79;
#endif
    }
};

// 只见前置声明、T(Source const&) noexcept 而 T(T&&) 会抛：直接原地构造，不经替换对象抛出。
void assignThrowingMoveFromIncomplete(co2::optional<ThrowingMoveFromUnrelated>& target,
                                      UnrelatedIncomplete const& src) {
    target = src;
}

struct UnrelatedIncomplete {
    int number;
};

ThrowingMoveFromUnrelated::ThrowingMoveFromUnrelated(
    UnrelatedIncomplete const& src) noexcept
    : value{src.number} {}

void optionalAndResultStorageHandleExplicitSfinacAndDerivedAliasing() {
    CHECK(pickOptionalOverload(7) == 2);
    CHECK(pickOptionalOverload(ExplicitNumber{7}) == 1);
    co2::optional<ExplicitNumber> const explicitOpt{9};
    CHECK(explicitOpt.has_value() and explicitOpt->value == 9);

    co2::optional<AcceptsIncomplete> fromIncomplete{AcceptsIncomplete{1}};
    IncompleteSource const incomplete{73};
    assignFromIncompleteSource(fromIncomplete, incomplete);
    CHECK(fromIncomplete.has_value() and fromIncomplete->value == 73);

    co2::optional<ThrowingMoveFromUnrelated> throwingMoveOpt;
    throwingMoveOpt.emplace(5);
    UnrelatedIncomplete const unrelated{81};
    assignThrowingMoveFromIncomplete(throwingMoveOpt, unrelated);
    CHECK(throwingMoveOpt.has_value() and throwingMoveOpt->value == 81);

    auto childPtr = std::make_shared<IncompleteDerived>(94);
    auto* const rawChild = childPtr.get();
    co2::optional<BaseOwningIncompleteDerived> incompleteOwner{
        BaseOwningIncompleteDerived{1, std::move(childPtr)}};
    assignIncompleteOwnedChild(incompleteOwner, *rawChild);
    CHECK(incompleteOwner.has_value() and incompleteOwner->value == 94);

    co2::optional<BaseOwner> owner{
        BaseOwner{1, std::make_shared<DerivedPayload>(42)}};
    owner = *owner->child;
    CHECK(owner.has_value() and owner->tag == 42);

    co2::detail::ResultStorage<StorageTree> root;
    root.emplace(1);
    root.get().next.reset(new co2::detail::ResultStorage<StorageTree>{});
    root.get().next->emplace(88);
    root = std::move(*root.get().next);
    CHECK(root.hasValue() and root.get().id == 88);
}

// ---- F9：引用返回类型的协程、协议细节加固（operator,、acceptsStopToken、Error 派生赋值） ----

struct RefReturnBox {
    struct promise_type {
        int* slot{};
        promise_type(int& target) noexcept : slot{&target} {}
        int& get_return_object() noexcept { return *slot; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_value(int const v) noexcept { *slot = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct VoidReturnTag {};
struct VoidReturnBox {
    struct promise_type {
        int* marker{};
        promise_type(int& m, VoidReturnTag) noexcept : marker{&m} {}
        void get_return_object() noexcept { *marker += 10; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() noexcept { *marker += 1; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct PrvalueProxyRefTag {};
struct RvalueProxyRefTag {};
struct ProxyRefTarget {
    int id;
};
struct ProxyToTarget {
    ProxyRefTarget* target;
    operator ProxyRefTarget&() const noexcept { return *target; }
};

struct PrvalueProxyPromise {
    ProxyRefTarget* chosen{};
    PrvalueProxyPromise(ProxyRefTarget& t, PrvalueProxyRefTag) noexcept : chosen{&t} {}
    ProxyToTarget get_return_object() noexcept { return ProxyToTarget{chosen}; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

struct RvalueProxyPromise {
    ProxyToTarget proxy;
    ProxyRefTarget* decoy{};
    RvalueProxyPromise(ProxyRefTarget& t, ProxyRefTarget& other, RvalueProxyRefTag) noexcept
        : proxy{&t}, decoy{&other} {}
    ProxyToTarget&& get_return_object() noexcept { return std::move(proxy); }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() noexcept { proxy.target = decoy; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

struct DualConversionTag {};
struct DualConversionProxy {
    ProxyRefTarget* explicitTarget;
    ProxyRefTarget* implicitTarget;
    explicit operator ProxyRefTarget volatile&() & noexcept { return *explicitTarget; }
    operator ProxyRefTarget volatile&() const& noexcept { return *implicitTarget; }
};

struct DualConversionPromise {
    DualConversionProxy proxy;
    DualConversionPromise(ProxyRefTarget& expTarget, ProxyRefTarget& impTarget,
                          DualConversionTag) noexcept
        : proxy{&expTarget, &impTarget} {}
    DualConversionProxy& get_return_object() noexcept { return proxy; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

int const globalArrayForRamp[3]{11, 22, 33};
int sampleRampFunction(int const x) noexcept { return x + 5; }

struct ArrayDecayReturn {
    int const* ptr;
    ArrayDecayReturn(int const* const p) noexcept : ptr{p} {}
    struct promise_type {
        int const (&get_return_object() noexcept)[3] { return globalArrayForRamp; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FunctionDecayReturn {
    int (*fn)(int) noexcept;
    FunctionDecayReturn(int (*const f)(int) noexcept) noexcept : fn{f} {}
    struct promise_type {
        int (&get_return_object() noexcept)(int) noexcept { return sampleRampFunction; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct MutableOnlySource {
    int value{71};
    MutableOnlySource() = default;
    MutableOnlySource(MutableOnlySource const&) noexcept = default;
};

struct FromMutableOnlySource {
    int value;
    FromMutableOnlySource(MutableOnlySource& src) noexcept : value{src.value} {}
    FromMutableOnlySource(MutableOnlySource const&) = delete;
    FromMutableOnlySource(MutableOnlySource&&) = delete;
    struct promise_type {
        MutableOnlySource source{};
        MutableOnlySource& get_return_object() noexcept { return source; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FromConstRampSource {
    struct Source {};
    enum class Constructor { mutableLvalue, constLvalue, mutableRvalue };
    Constructor chosen;

    FromConstRampSource(Source&) noexcept : chosen{Constructor::mutableLvalue} {}
    FromConstRampSource(Source const&) noexcept : chosen{Constructor::constLvalue} {}
    FromConstRampSource(Source&&) noexcept : chosen{Constructor::mutableRvalue} {}

    struct promise_type {
        Source source;
        Source const& get_return_object() const noexcept { return source; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FromConstRampSourceWithoutMove : FromConstRampSource {
    using FromConstRampSource::FromConstRampSource;
    FromConstRampSourceWithoutMove(Source&&) = delete;
};

template <class Return>
auto returnsFromConstSource() CO2_BEG(Return, ()) { CO2_RETURN(); }
CO2_END

} // namespace

namespace co2 {
template <> struct coroutine_traits<int&> {
    using promise_type = RefReturnBox::promise_type;
};
template <> struct coroutine_traits<void> {
    using promise_type = VoidReturnBox::promise_type;
};
template <> struct coroutine_traits<ProxyRefTarget&> {
    using promise_type = PrvalueProxyPromise;
};
template <> struct coroutine_traits<ProxyRefTarget const&> {
    using promise_type = RvalueProxyPromise;
};
template <> struct coroutine_traits<ProxyRefTarget volatile&> {
    using promise_type = DualConversionPromise;
};
} // namespace co2

namespace {

auto writesIntoRefReturn(int& cell) CO2_BEG(int&, (cell)) { CO2_RETURN(51); }
CO2_END

auto returnsViaPrvalueProxy(ProxyRefTarget& t, PrvalueProxyRefTag tag)
    CO2_BEG(ProxyRefTarget&, (t, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsViaRvalueProxy(ProxyRefTarget& t, ProxyRefTarget& other, RvalueProxyRefTag tag)
    CO2_BEG(ProxyRefTarget const&, (t, other, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsViaDualConversionProxy(ProxyRefTarget& expTarget, ProxyRefTarget& impTarget,
                                   DualConversionTag tag)
    CO2_BEG(ProxyRefTarget volatile&, (expTarget, impTarget, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsDecayedArray() CO2_BEG(ArrayDecayReturn, ()) { CO2_RETURN(); }
CO2_END

auto returnsDecayedFunction() CO2_BEG(FunctionDecayReturn, ()) { CO2_RETURN(); }
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto returnsFromMutableSource() CO2_BEG(FromMutableOnlySource, ()) { CO2_RETURN(); }
CO2_END
#endif

auto runsVoidCoroutine(int& marker, VoidReturnTag tag) CO2_BEG(void, (marker, tag)) {
    static_cast<void>(tag);
    marker += 100;
    CO2_RETURN();
}
CO2_END

struct ValueTicketFromPromiseRef {
    int number;
    struct promise_type;
};

struct ValueTicketFromPromiseRef::promise_type {
    ValueTicketFromPromiseRef ticket{1};
    ValueTicketFromPromiseRef& get_return_object() noexcept { return ticket; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_value(int const next) noexcept { ticket.number = next; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

auto mutatesPromiseTicketInBody() CO2_BEG(ValueTicketFromPromiseRef, ()) {
    CO2_RETURN(9);
}
CO2_END

#if CO2_CPLUSPLUS >= 201703L
struct ExplicitReturnBox {
    int number;
    explicit ExplicitReturnBox(int const n) noexcept : number{n} {}
    explicit ExplicitReturnBox(ExplicitReturnBox&& other) noexcept : number{other.number} {}
    ExplicitReturnBox(ExplicitReturnBox const&) = delete;

    struct promise_type {
        ExplicitReturnBox get_return_object() noexcept { return ExplicitReturnBox{37}; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto returnsExplicitMoveBox() CO2_BEG(ExplicitReturnBox, ()) { CO2_RETURN(); }
CO2_END

struct CopyOnlyReturnBox {
    int number;
    explicit CopyOnlyReturnBox(int const n) noexcept : number{n} {}
    CopyOnlyReturnBox(CopyOnlyReturnBox const&) noexcept = default;
    CopyOnlyReturnBox(CopyOnlyReturnBox&&) = delete;

    struct promise_type {
        CopyOnlyReturnBox get_return_object() noexcept { return CopyOnlyReturnBox{38}; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto returnsCopyOnlyBox() CO2_BEG(CopyOnlyReturnBox, ()) { CO2_RETURN(); }
CO2_END
#endif

struct PoisonComma {};
template <class T> void operator,(PoisonComma, T) = delete;

struct CommaCompletionAwaiter : co2::suspend_never {
    PoisonComma await_completion() const noexcept { return {}; }
};

struct CommaPromise {
    PoisonComma return_stopped() noexcept { return {}; }
    PoisonComma return_error(co2::Error) noexcept { return {}; }
    static PoisonComma get_return_object_on_allocation_failure() noexcept { return {}; }
};

static_assert(co2::detail::HasAwaitCompletion<CommaCompletionAwaiter>::type::value,
              "HasAwaitCompletion must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasReturnStopped<CommaPromise>::type::value,
              "HasReturnStopped must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasReturnError<CommaPromise>::type::value,
              "HasReturnError must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasAllocationFailureObject<CommaPromise>::value,
              "HasAllocationFailureObject must ignore overloaded/deleted operator,");

struct DerivedError : co2::Error {
    int context;
    DerivedError(std::error_code const code, int const ctx) noexcept
        : co2::Error{code}, context{ctx} {}
};

struct DerivedCompletion : co2::Completion {
    int context;
    DerivedCompletion(co2::Completion base, int const ctx) noexcept
        : co2::Completion{std::move(base)}, context{ctx} {}
};

#if defined(__cpp_impl_coroutine)
namespace mixed_co_await_spelling {

struct DualAwaitable {
    struct MemberReady : co2::suspend_never {
        int await_resume() const noexcept { return 1; }
    };
    MemberReady operator co_await() const noexcept { return {}; }
};

struct AdlReady : co2::suspend_never {
    int await_resume() const noexcept { return 2; }
};
template <class T> AdlReady operator_co_await(T&&) noexcept { return {}; }

auto awaitsDual() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, DualAwaitable{});
    CO2_RETURN(got);
}
CO2_END

} // namespace mixed_co_await_spelling
#endif

struct ImmovableFn {
    ImmovableFn() = default;
    ImmovableFn(ImmovableFn const&) = delete;
    void operator()() const noexcept {}
};
static_assert(not std::is_constructible<co2::detail::MoveOnlyFunction<void()>,
                                        ImmovableFn&>::value,
              "MoveOnlyFunction must report non-constructible for immovable lvalues");

void protocolHardeningHolds() {
    int target = 0;
    int& ref = writesIntoRefReturn(target);
    CHECK(&ref == &target and target == 51);
    ProxyRefTarget firstTarget{1}, secondTarget{2};
    CHECK(&returnsViaPrvalueProxy(firstTarget, PrvalueProxyRefTag{}) == &firstTarget);
    CHECK(&returnsViaRvalueProxy(firstTarget, secondTarget, RvalueProxyRefTag{}) ==
          &firstTarget);
    CHECK(&returnsViaDualConversionProxy(firstTarget, secondTarget, DualConversionTag{}) ==
          &secondTarget);
    CHECK(returnsDecayedArray().ptr == globalArrayForRamp);
    CHECK(returnsDecayedFunction().fn(37) == 42);
    using Constructor = FromConstRampSource::Constructor;
    CHECK(returnsFromConstSource<FromConstRampSource>().chosen == Constructor::constLvalue);
    CHECK(returnsFromConstSource<FromConstRampSourceWithoutMove>().chosen ==
          Constructor::constLvalue);
#if CO2_CPLUSPLUS >= 201703L
    CHECK(returnsFromMutableSource().value == 71);
#endif
    int voidMarker = 0;
    runsVoidCoroutine(voidMarker, VoidReturnTag{});
    CHECK(voidMarker == 111);
    CHECK(mutatesPromiseTicketInBody().number == 1);
#if CO2_CPLUSPLUS >= 201703L
    CHECK(returnsExplicitMoveBox().number == 37);
    CHECK(returnsCopyOnlyBox().number == 38);
#endif

    auto const mutableTwoArg = [step = 10](co2::Continuation<int> done,
                                           co2::stop_token token) mutable {
        step += token.stop_possible() ? 1 : 2;
        done(step);
    };
    CHECK(co2::syncWait(co2::fromCallback<int>(mutableTwoArg)) == 12);

    DerivedError e1{std::make_error_code(std::errc::io_error), 1};
    DerivedError const e2{std::make_error_code(std::errc::timed_out), 2};
    e1 = e2;
    CHECK(e1.code() == std::make_error_code(std::errc::timed_out) and e1.context == 2);

    DerivedCompletion c1{co2::Completion::error(e1), 10};
    DerivedCompletion const c2{co2::Completion::stopped(), 20};
    c1 = c2;
    CHECK(c1.isStopped() and c1.context == 20);

#if defined(__cpp_impl_coroutine)
    CHECK(co2::syncWait(mixed_co_await_spelling::awaitsDual()) == 1);
#endif
}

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
    explicitMoveParametersAndWrappersDirectInitialise();
    elementsOfFindsAdlBeginAndSupportsNonDefaultSentinelIterators();
    optionalAndResultStorageHandleExplicitSfinacAndDerivedAliasing();
    protocolHardeningHolds();
    std::cout << "regression guard tests passed\n";
}
