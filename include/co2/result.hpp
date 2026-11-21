#pragma once

#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "co2/config.hpp"
#include "co2/contract.hpp"
#include "co2/detail/copy_from.hpp"
#include "co2/error.hpp"

// co2::Result<T>：一个操作的三种结果之一——值、错误（co2::Error）、已停止。
// CO2_AWAIT_SET(r, co2::asResult(x)) 得到它；普通的 CO2_AWAIT 不产生它，而是把错误与
// 已停止向上传播。T 可以是 void。
//
// co2::Unit：空的值类型。Task<void> 的根返回 co2::optional<co2::Unit>，与非 void 的根
// 同形。

namespace co2 {

struct Unit {
    friend bool operator==(Unit, Unit) noexcept { return true; }
    friend bool operator!=(Unit, Unit) noexcept { return false; }
};

template <class T> struct Result {
    static_assert(std::is_object<T>::value && not std::is_array<T>::value,
                  "co2::Result<T> requires void or a non-array object type");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "co2::Result<T> cannot hold cv-qualified objects");
    static_assert(not std::is_same<T, Error>::value,
                  "co2::Result<co2::Error> is not allowed: its value and its error "
                  "would be indistinguishable");

    using value_type = T;

    // 圆括号是有意的：泛型 T 上花括号可能选中 initializer_list 构造函数。Result 自己的
    // 委托与内部构造同样用圆括号（codex6#2）：T 是 std::initializer_list<E> 时
    // Result(T) 就是 Result 的 initializer_list 构造函数，E 能由 Stopped / Error 构造
    // （E = std::any，或带模板构造函数的类型）时 Result{Stopped{}} 选中它——委托给自己；
    // Result{Error{code}} 把错误包成了值。
    //
    // 放进值的三个构造函数都先委托给"已停止"，再在函数体里构造值，state 与 placement new
    // 写在同一个完整表达式里（codex5#5）：T 的移动 / 复制构造函数若带默认实参，那个临时
    // 对象在值构造好之后才析构。它抛出时委托的构造函数已经完成，析构函数照常运行，state
    // 已是 value，值被销毁；不委托时构造函数异常退出，析构函数不运行，值漏了。
    Result(T value) noexcept(std::is_nothrow_move_constructible<T>::value)
        : Result(Stopped{}) {
        state = (static_cast<void>(::new (static_cast<void*>(
                     std::addressof(storage.value))) T(std::move(value))),
                 State::value);
    }

    Result(Error error) noexcept : state{State::error} {
        ::new (static_cast<void*>(std::addressof(storage.error))) Error{std::move(error)};
    }

    // 错误码枚举直接构造出"错误"，理由同 Error 的枚举构造函数。
    //
    // 例外：T 是能由这个枚举**隐式**转换得到的类类型（典型是
    // Result<std::error_code>）时构造编不过。否则 Result<std::error_code>{errc} 静默成了
    // "错误"，而调用方多半想要的是值；调用方必须写明 T{code} 或 Error{code}。
    //
    // 只看隐式转换：T 只有 explicit T(Enum) 时，枚举本来就不能隐式变成 T，Result(T)
    // 在这里不可行；若也让位，return Errc::gone; 从 Result<T> 返回错误就编不过了
    // （codex2#4）。
    //
    // 只看类类型：算术类型 T 也能由非作用域枚举隐式转换（整型提升），但那不是 T 声明了
    // 接受错误码。若不分类别一概让位，Result<int> r = my::timed_out; 就会悄悄变成
    // 值 110。
    //
    // 按实参本身的值类别判断（codex3#8），但构造函数本身按值接收（codex4#1）：按值时
    // 静态常量（static constexpr Errc fallback）只读值、不被 odr-use，类外不定义也能
    // 链接；位域里的枚举也能直接传。值类别交给下面那个删除的转发引用重载：只在实参
    // 本身（E&&）能隐式变成类类型 T 时参与，与按值的构造同为精确匹配、谁也不比谁更
    // 特殊，构造于是编不过——与 Result<std::error_code>{errc} 一样要求写明 T{code} 或
    // Error{code}。它不参与时只剩按值的这一个，照常构造出"错误"。被删除的重载从不被
    // 调用，引用也就从不绑定。
    template <class Enum, class = typename std::enable_if<
                              std::is_error_code_enum<Enum>::value>::type>
    Result(Enum const code) noexcept : Result(Error(code)) {}

    template <class E, class Enum = typename std::decay<E>::type,
              class = typename std::enable_if<
                  std::is_error_code_enum<Enum>::value && std::is_class<T>::value &&
                  std::is_convertible<E&&, T>::value>::type>
    Result(E&& code) = delete;

    static Result stopped() noexcept { return Result(Stopped{}); }

    // T 不可复制时这不是复制构造函数，Result 也就不可复制（见 CopyFrom）；按值的赋值
    // 运算符随之只接受右值。
    Result(detail::CopyFrom<Result, std::is_copy_constructible<T>::value> const& other)
        : Result(Stopped{}) {
        if (other.state == State::value)
            state = (static_cast<void>(::new (static_cast<void*>(
                         std::addressof(storage.value))) T(other.storage.value)),
                     State::value);
        else if (other.state == State::error)
            state = (static_cast<void>(::new (static_cast<void*>(
                         std::addressof(storage.error))) Error{other.storage.error}),
                     State::error);
    }

    Result(Result&& other) noexcept(std::is_nothrow_move_constructible<T>::value)
        : Result(Stopped{}) {
        if (other.state == State::value)
            state = (static_cast<void>(::new (static_cast<void*>(std::addressof(
                         storage.value))) T(std::move(other.storage.value))),
                     State::value);
        else if (other.state == State::error)
            state = (static_cast<void>(::new (static_cast<void*>(std::addressof(
                         storage.error))) Error{std::move(other.storage.error)}),
                     State::error);
    }

    // 先销毁再构造。T 的移动构造抛出时本对象变为已停止，而不是留下一个半死的值。state
    // 与 placement new 在同一个完整表达式里置位，理由同构造函数（codex5#5）。
    Result& operator=(Result other) noexcept(std::is_nothrow_move_constructible<T>::value) {
        destroy();
        state = State::stopped;
        if (other.state == State::value)
            state = (static_cast<void>(::new (static_cast<void*>(std::addressof(
                         storage.value))) T(std::move(other.storage.value))),
                     State::value);
        else if (other.state == State::error)
            state = (static_cast<void>(::new (static_cast<void*>(std::addressof(
                         storage.error))) Error{std::move(other.storage.error)}),
                     State::error);
        return *this;
    }

    ~Result() { destroy(); }

    bool hasValue() const noexcept { return state == State::value; }
    bool hasError() const noexcept { return state == State::error; }
    bool isStopped() const noexcept { return state == State::stopped; }
    explicit operator bool() const noexcept { return state == State::value; }

    // 前置条件：hasValue()。
    T& value() & noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return storage.value;
    }

    T const& value() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return storage.value;
    }

    T&& value() && noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return std::move(storage.value);
    }

    // 前置条件：hasError()。
    Error const& error() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return storage.error;
    }

    Error&& error() && noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return std::move(storage.error);
    }

  private:
    struct Stopped {};
    enum class State : unsigned char { value, error, stopped };

    explicit Result(Stopped) noexcept : state{State::stopped} {}

    void destroy() noexcept {
        if (state == State::value)
            storage.value.~T();
        else if (state == State::error)
            storage.error.~Error();
    }

    union Storage {
        Storage() noexcept {}
        ~Storage() {}
        T value;
        Error error;
    } storage;
    State state;
};

template <> struct Result<void> {
    using value_type = void;

    Result() noexcept : state{State::value} {}

    Result(Error error) noexcept : state{State::error} {
        ::new (static_cast<void*>(std::addressof(storage.error))) Error{std::move(error)};
    }

    template <class Enum, class = typename std::enable_if<
                              std::is_error_code_enum<Enum>::value>::type>
    Result(Enum const code) noexcept : Result(Error(code)) {}

    static Result stopped() noexcept { return Result(Stopped{}); }

    Result(Result const& other) noexcept : state{other.state} {
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{other.storage.error};
    }

    Result(Result&& other) noexcept : state{other.state} {
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{std::move(other.storage.error)};
    }

    Result& operator=(Result other) noexcept {
        destroy();
        state = other.state;
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{std::move(other.storage.error)};
        return *this;
    }

    ~Result() { destroy(); }

    bool hasValue() const noexcept { return state == State::value; }
    bool hasError() const noexcept { return state == State::error; }
    bool isStopped() const noexcept { return state == State::stopped; }
    explicit operator bool() const noexcept { return state == State::value; }

    // 前置条件：hasValue()。
    void value() const noexcept { CO2_CONTRACT_CHECK(state == State::value); }

    // 前置条件：hasError()。
    Error const& error() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return storage.error;
    }

    Error&& error() && noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return std::move(storage.error);
    }

  private:
    struct Stopped {};
    enum class State : unsigned char { value, error, stopped };

    explicit Result(Stopped) noexcept : state{State::stopped} {}

    void destroy() noexcept {
        if (state == State::error) storage.error.~Error();
    }

    union Storage {
        Storage() noexcept {}
        ~Storage() {}
        Error error;
    } storage;
    State state;
};

// 布局钉死（与 Error 一起）：两种构建下大小相同。
static_assert(sizeof(Result<int>) == sizeof(Error) + alignof(Error),
              "co2::Result<int> must be an Error plus one alignment unit in both builds");
static_assert(sizeof(Result<void>) == sizeof(Error) + alignof(Error),
              "co2::Result<void> must be an Error plus one alignment unit in both builds");

} // namespace co2
