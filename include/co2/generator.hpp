#pragma once

#include <cstddef>
#include <exception>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

#include "co2/contract.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/exception_pointer_slot.hpp"
#include "co2/detail/late_init.hpp"
#include "co2/detail/result_storage.hpp"

// co2：与 std::generator<Ref, V> 同形的同步生成器。
//
//   Generator<int>          yield 值：prvalue 被移进帧，左值被复制（std 的 copy 路径）
//   Generator<T const&>     yield 左值：只记地址，不复制；yield 右值：存进帧（const 右值复制）
//   Generator<T, V>         显式 value_type
//
// 嵌套：CO2_YIELD(co2::elements_of(inner())) 把 inner 的元素直接交给根的消费者。所有
// 层共享根 promise 上的簿记（当前元素、最内层活动协程）；消费者的 ++ 直接恢复最内层，
// 内层结束时对称转移回父层，栈深不随嵌套深度增长。内层逃出的异常在父层的
// elements_of 恢复点重新抛出（受限于宏状态机，CO2_YIELD 不能放进 try 块），
// 经由父层帧逐层上抛到消费者。
//
// 与 std::generator 的差别：co2 不能让宏展开里的临时对象活过挂起点，因此 yield 的
// prvalue 被移进帧保存（多一次移动；设计稿 D11）。C++14 的 range-for 要求 begin/end
// 同型，因此 end() 返回一个哨兵迭代器，同时也提供 default_sentinel_t 比较。

namespace co2 {

template <class Ref, class V = void> struct Generator;

struct default_sentinel_t {};

namespace detail {

template <class Range> struct ElementsOf { Range range; };

// 成对选择范围协议：内置数组 → 成对且形成合法（可解引用、可递增、可判不等）迭代器/哨兵的
// 成员 begin/end → 成对的 ADL 非成员 begin/end。按协议枚举分派到独立的类模板特化，避免在
// 数组或成对成员已经可用时仍然实例化命名空间里带 auto 返回类型推导的泛型自由 begin/end。
namespace range_access {
void begin() = delete;
void end() = delete;

template <class Iter, class Sentinel>
using ValidIteratorAndSentinel = decltype(
    static_cast<void>(*std::declval<Iter&>()),
    static_cast<void>(++std::declval<Iter&>()),
    static_cast<void>(static_cast<bool>(std::declval<Iter&>() != std::declval<Sentinel&>())));

template <class R, class = void> struct HasValidMemberRange : std::false_type {};
template <class R>
struct HasValidMemberRange<
    R, ValidIteratorAndSentinel<
           typename std::decay<decltype(std::declval<R&>().begin())>::type,
           typename std::decay<decltype(std::declval<R&>().end())>::type>>
    : std::true_type {};

enum class RangeProtocol { array, member, adl };

template <class R>
using SelectRangeProtocol = std::integral_constant<
    RangeProtocol,
    std::is_array<typename std::remove_reference<R>::type>::value
        ? RangeProtocol::array
        : (HasValidMemberRange<R>::value ? RangeProtocol::member : RangeProtocol::adl)>;

template <RangeProtocol> struct RangeDispatch;

template <> struct RangeDispatch<RangeProtocol::array> {
    template <class T, std::size_t N>
    static constexpr T* beginOf(T (&array)[N]) noexcept {
        return array;
    }
    template <class T, std::size_t N>
    static constexpr T* endOf(T (&array)[N]) noexcept {
        return array + N;
    }
};

template <> struct RangeDispatch<RangeProtocol::member> {
    template <class R> static auto beginOf(R& range) -> decltype(range.begin()) {
        return range.begin();
    }
    template <class R> static auto endOf(R& range) -> decltype(range.end()) {
        return range.end();
    }
};

template <> struct RangeDispatch<RangeProtocol::adl> {
    template <class R> static auto beginOf(R& range) -> decltype(begin(range)) {
        return begin(range);
    }
    template <class R> static auto endOf(R& range) -> decltype(end(range)) {
        return end(range);
    }
};

template <class R>
auto rangeBegin(R& range) -> decltype(
    RangeDispatch<SelectRangeProtocol<R>::value>::beginOf(range)) {
    return RangeDispatch<SelectRangeProtocol<R>::value>::beginOf(range);
}

template <class R>
auto rangeEnd(R& range) -> decltype(
    RangeDispatch<SelectRangeProtocol<R>::value>::endOf(range)) {
    return RangeDispatch<SelectRangeProtocol<R>::value>::endOf(range);
}
} // namespace range_access

template <class Ref, class V> struct GeneratorTraits {
    static_assert(std::is_void<V>::value ||
                      (std::is_object<V>::value &&
                       std::is_same<V, typename std::remove_cv<V>::type>::value),
                  "Generator<Ref, V>: V must be void or a cv-unqualified object type");
    static_assert(std::is_reference<Ref>::value || std::is_object<Ref>::value,
                  "Generator<Ref, V>: Ref must be a reference or an object type");

    using value_type = typename std::conditional<
        std::is_void<V>::value,
        typename std::remove_cv<typename std::remove_reference<Ref>::type>::type,
        V>::type;
    using reference =
        typename std::conditional<std::is_void<V>::value, Ref&&, Ref>::type;
    using yielded = typename std::conditional<std::is_reference<reference>::value,
                                              reference, reference const&>::type;
};

template <class> struct AlwaysFalse : std::false_type {};

struct NoAwaitInGenerator {};

template <class Ref, class V> struct GeneratorPromise {
    using Traits = GeneratorTraits<Ref, V>;
    using yielded = typename Traits::yielded;
    using Element = typename std::remove_reference<yielded>::type;
    using Stored = typename std::remove_cv<Element>::type;
    using Handle = coroutine_handle<GeneratorPromise>;

    // 声明构造函数是为了让它不是聚合类型：C++20 起聚合可以用圆括号初始化，协程的第一个
    // 参数若是指针，就会被拿去初始化 current。
    // 用户提供的空构造函数（codex6 扫描）：ramp 以 Promise() 构造 promise，那是值初始化；
    // = default 时先把整个 promise（含结果存储）清零。成员都有自己的初始化。
    GeneratorPromise() noexcept {}

    Generator<Ref, V> get_return_object() noexcept;

    suspend_always initial_suspend() noexcept { return {}; }

    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }

        // 内层结束：把活动协程改回父层并对称转移过去；根结束：停在 final suspend。
        coroutine_handle<> await_suspend(Handle const self) noexcept {
            auto& promise = self.promise();
            if (not promise.parent) return noop_coroutine();
            promise.root->active = promise.parent;
            return promise.parent;
        }

        void await_resume() const noexcept {}
    };

    FinalAwaiter final_suspend() noexcept { return {}; }

    void return_void() noexcept {}

#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() noexcept { error = std::current_exception(); }
#endif

    // std::generator 删除 await_transform：生成器体内不允许 co_await。
    template <class Awaitable>
    NoAwaitInGenerator await_transform(Awaitable&&) noexcept {
        static_assert(AlwaysFalse<Awaitable>::value,
                      "co_await is not allowed inside a co2::Generator");
        return {};
    }

    // ---- yield 左值（yielded 是左值引用）：只记地址 ----

    template <class U = yielded,
              class = typename std::enable_if<std::is_lvalue_reference<U>::value>::type>
    suspend_always yield_value(yielded value) noexcept {
        root->current = std::addressof(value);
        return {};
    }

    // ---- yield prvalue / 需要复制的左值：保存在本层帧里，恢复时销毁 ----

    struct StoredYieldAwaiter {
        GeneratorPromise* promise;

        bool await_ready() const noexcept { return false; }
        void await_suspend(coroutine_handle<>) const noexcept {}
        void await_resume() const noexcept { promise->stored.reset(); }
    };

    template <class U = yielded,
              class = typename std::enable_if<
                  (not std::is_lvalue_reference<U>::value ||
                   std::is_const<typename std::remove_reference<U>::type>::value) &&
                  (std::is_move_constructible<Stored>::value ||
                   std::is_copy_constructible<Stored>::value)>::type>
    StoredYieldAwaiter yield_value(Stored&& value) {
        using Source = typename std::conditional<std::is_move_constructible<Stored>::value,
                                                 Stored&&, Stored const&>::type;
        return store(static_cast<Source>(value));
    }

    template <class U = yielded,
              class = typename std::enable_if<
                  std::is_rvalue_reference<U>::value &&
                  std::is_constructible<Stored, Stored const&>::value>::type>
    StoredYieldAwaiter yield_value(Stored const& value) {
        return store(value);
    }

    // yielded 是 `T const&` 时，const 右值绑不上上面的 `Stored&&`，只能落到"记地址"的重载
    // ——而宏展开里的临时对象活不过挂起点（D10）。const 右值因此单独一个重载，存一份副本。
    template <class U = yielded,
              class = typename std::enable_if<
                  std::is_lvalue_reference<U>::value &&
                  std::is_const<typename std::remove_reference<U>::type>::value &&
                  std::is_constructible<Stored, Stored const&>::value>::type>
    StoredYieldAwaiter yield_value(Stored const&& value) {
        return store(static_cast<Stored const&>(value));
    }

    // 同上，但 Stored 不可复制：没有办法让这个 const 右值活过挂起点（移不动、也复制不了），
    // 若让它落到"记地址"的重载，消费者读到的是已析构的临时对象。禁止，编译期报错。
    // （代价：yield std::move(帧局部的 const 对象) 原本安全，现在也被拒绝——改为 yield 左值。）
    template <class U = yielded,
              class = typename std::enable_if<
                  std::is_lvalue_reference<U>::value &&
                  std::is_const<typename std::remove_reference<U>::type>::value &&
                  not std::is_constructible<Stored, Stored const&>::value>::type,
              class = void>
    void yield_value(Stored const&& value) = delete;

    // ---- yield elements_of(...)：嵌套生成器或任意范围 ----

    struct NestedAwaiter {
        Generator<Ref, V> nested;

        bool await_ready() const noexcept { return false; }

        coroutine_handle<> await_suspend(Handle const parent) noexcept {
            auto& parentPromise = parent.promise();
            auto const child = nested.handle;
            CO2_CONTRACT_CHECK(child && not nested.started);
            nested.started = true;
            auto& childPromise = child.promise();
            childPromise.root = parentPromise.root;
            childPromise.parent = parent;
            // awaiter 已经在父层帧的槽里，地址稳定：根被中途销毁时靠它摘掉这份所有权。
            childPromise.owner = &nested;
            parentPromise.root->active = child;
            return child;
        }

        // 内层逃出的异常在这里（父层的 elements_of 表达式处）重新抛出。
        void await_resume() {
#if CO2_HAS_EXCEPTIONS
            auto& childPromise = nested.handle.promise();
            if (childPromise.error) std::rethrow_exception(childPromise.error);
#endif
        }
    };

    // 右值的同型生成器直接接管；其他任何范围（含左值生成器）包成一个新的同型生成器。
    template <class Range> NestedAwaiter yield_value(ElementsOf<Range> elements) {
        return NestedAwaiter{toGenerator(std::forward<Range>(elements.range),
                                         std::is_same<Range, Generator<Ref, V>>{})};
    }

    // 生成器体内逃出的异常在 begin() / ++ 处抛给消费者。禁用异常的构建里生成器不会
    // 失败：体内不能等待，也就没有错误与已停止这两种结果。
    void rethrowIfFailed() {
#if CO2_HAS_EXCEPTIONS
        if (not error) return;
        auto pending = std::exception_ptr{};
        std::swap(pending, error);
        std::rethrow_exception(pending);
#endif
    }

    Element* current{};
    Handle active;
    GeneratorPromise* root{this};
    Handle parent;
    Generator<Ref, V>* owner{}; // 嵌套时：父层 awaiter 里拥有本帧的那个 Generator
#if CO2_HAS_EXCEPTIONS
    std::exception_ptr error;
#else
    // 占位：promise 的布局与开着异常时相同（否则 stored 前移一个指针）。全零即空的
    // exception_ptr。
    ExceptionPointerSlot error{};
#endif
    static_assert(sizeof(error) == exceptionPointerSize && alignof(decltype(error)) ==
                                                               alignof(void*),
                  "GeneratorPromise must have the same layout with and without "
                  "exceptions");
    ResultStorage<Stored> stored;

  private:
    template <class Value> StoredYieldAwaiter store(Value&& value) {
        stored.reset();
        root->current = std::addressof(stored.emplace(std::forward<Value>(value)));
        return StoredYieldAwaiter{this};
    }

    template <class Range>
    static Generator<Ref, V> toGenerator(Range&& range, std::true_type) noexcept {
        return std::move(range);
    }

    template <class Range>
    static Generator<Ref, V> toGenerator(Range&& range, std::false_type);
};

// 生成器体内禁止 co_await，槽里只会出现这四种 awaiter，最大的是持有嵌套生成器的
// NestedAwaiter（句柄 + 标志）。帧里不必带 8 个指针的通用 awaiter 槽。
template <class Ref, class V>
struct AwaitStorageSize<GeneratorPromise<Ref, V>>
    : std::integral_constant<std::size_t, 2U * sizeof(void*)> {
    using Promise = GeneratorPromise<Ref, V>;
    using Slot = AwaitSlot<2U * sizeof(void*)>;
    static_assert(Slot::template isInline<suspend_always>() &&
                      Slot::template isInline<typename Promise::FinalAwaiter>() &&
                      Slot::template isInline<typename Promise::StoredYieldAwaiter>() &&
                      Slot::template isInline<typename Promise::NestedAwaiter>(),
                  "every generator awaiter must fit the two-pointer slot");
};

} // namespace detail

// std::ranges::elements_of 的 C++14 拼写（函数：没有 CTAD）。左值范围按引用持有。
template <class Range> detail::ElementsOf<Range> elements_of(Range&& range) {
    return detail::ElementsOf<Range>{std::forward<Range>(range)};
}

template <class Ref, class V> struct Generator {
    using promise_type = detail::GeneratorPromise<Ref, V>;
    using value_type = typename detail::GeneratorTraits<Ref, V>::value_type;
    using reference = typename detail::GeneratorTraits<Ref, V>::reference;
    using yielded = typename detail::GeneratorTraits<Ref, V>::yielded;

    struct iterator {
        using value_type = typename Generator::value_type;
        using reference = typename Generator::reference;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using iterator_category = std::input_iterator_tag;

        iterator() noexcept = default;

        // reference 是值类型（Generator<T, T>）时解引用要复制，复制可能抛出就不是
        // noexcept。std::generator 写的是 is_nothrow_copy_constructible_v<reference>，
        // 对右值引用的 reference（默认的 Generator<T>）会得出 false；这里引用类型的
        // reference 只是转换引用，不会抛出，保持 noexcept。
        reference operator*() const
            noexcept(std::is_reference<reference>::value ||
                     std::is_nothrow_copy_constructible<reference>::value) {
            CO2_CONTRACT_CHECK(not atEnd());
            return static_cast<reference>(*root->current);
        }

        // 恢复最内层活动协程。
        iterator& operator++() {
            CO2_CONTRACT_CHECK(not atEnd());
            root->active.resume();
            root->rethrowIfFailed();
            return *this;
        }

        void operator++(int) { ++*this; }

        friend bool operator==(iterator const& left, iterator const& right) noexcept {
            return left.atEnd() == right.atEnd();
        }

        friend bool operator!=(iterator const& left, iterator const& right) noexcept {
            return not(left == right);
        }

        friend bool operator==(iterator const& it, default_sentinel_t) noexcept {
            return it.atEnd();
        }

        friend bool operator==(default_sentinel_t, iterator const& it) noexcept {
            return it.atEnd();
        }

        friend bool operator!=(iterator const& it, default_sentinel_t) noexcept {
            return not it.atEnd();
        }

        friend bool operator!=(default_sentinel_t, iterator const& it) noexcept {
            return not it.atEnd();
        }

      private:
        explicit iterator(promise_type* const root_) noexcept : root{root_} {}

        bool atEnd() const noexcept { return root == nullptr || root->active.done(); }

        promise_type* root{};

        friend struct Generator;
    };

    Generator() noexcept = default;

    Generator(Generator&& other) noexcept
        : handle{other.handle}, started{other.started} {
        other.handle = nullptr;
        other.started = false;
    }

    Generator& operator=(Generator&& other) noexcept {
        if (this == &other) return *this;
        reset();
        handle = other.handle;
        started = other.started;
        other.handle = nullptr;
        other.started = false;
        return *this;
    }

    Generator(Generator const&) = delete;
    Generator& operator=(Generator const&) = delete;

    ~Generator() { reset(); }

    explicit operator bool() const noexcept { return static_cast<bool>(handle); }

    // 只能调用一次：运行到第一个 yield。
    iterator begin() {
        CO2_CONTRACT_CHECK(handle && not started);
        started = true;
        auto& promise = handle.promise();
        promise.active = handle;
        handle.resume();
        promise.rethrowIfFailed();
        return iterator{&promise};
    }

    iterator end() const noexcept { return iterator{}; }

  private:
    explicit Generator(coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}

    void reset() noexcept {
        if (not handle) return;
        destroyNested();
        handle.destroy();
        handle = nullptr;
        started = false;
    }

    // 嵌套生成器由父层帧里的 awaiter 拥有：直接销毁根会逐层递归（根帧 → awaiter → 子帧
    // → ……），本机栈深随嵌套深度增长。中途销毁根时先从最内层的活动协程往外逐层销毁，
    // 并把父层 awaiter 里的句柄置空；轮到父层帧销毁时，它的 awaiter 已经不拥有任何东西。
    void destroyNested() noexcept {
        auto& promise = handle.promise();
        // 未启动的没有内层；自己是别人内层的只会在跑完之后被销毁，那时也没有内层。
        if (not started || promise.root != &promise) return;
        auto innermost = promise.active;
        while (innermost != handle) {
            auto& inner = innermost.promise();
            auto const parent = inner.parent;
            inner.owner->handle = nullptr;
            innermost.destroy();
            innermost = parent;
        }
    }

    coroutine_handle<promise_type> handle;
    bool started{};

    friend struct detail::GeneratorPromise<Ref, V>;
};

namespace detail {

template <class Ref, class V>
Generator<Ref, V> GeneratorPromise<Ref, V>::get_return_object() noexcept {
    return Generator<Ref, V>{Handle::from_promise(*this)};
}

// elements_of(range)：把任意范围包成同型生成器。左值范围按引用捕获。
// 按内置数组 → 成员 → ADL 的顺序查找 begin / end，并用 LateInit::emplaceFrom 原地保存起止
// 迭代器，不要求迭代器可默认构造或可赋值，也不在 C++17 起要求迭代器可移动构造。
template <class Ref, class V, class Range>
auto rangeGenerator(Range range)
    CO2_BEG((Generator<Ref, V>), (range),
            ::co2::detail::LateInit<typename std::decay<
                decltype(::co2::detail::range_access::rangeBegin(range))>::type>
                first;
            ::co2::detail::LateInit<typename std::decay<
                decltype(::co2::detail::range_access::rangeEnd(range))>::type>
                last;) {
    first.emplaceFrom([&] { return ::co2::detail::range_access::rangeBegin(range); });
    last.emplaceFrom([&] { return ::co2::detail::range_access::rangeEnd(range); });
    for (; first.get() != last.get(); ++first.get()) {
        CO2_YIELD(*first.get());
    }
}
CO2_END

template <class Ref, class V>
template <class Range>
Generator<Ref, V> GeneratorPromise<Ref, V>::toGenerator(Range&& range,
                                                        std::false_type) {
    return ::co2::detail::rangeGenerator<Ref, V, Range>(std::forward<Range>(range));
}

} // namespace detail
} // namespace co2
