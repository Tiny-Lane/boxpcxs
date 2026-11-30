#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

namespace pc_compat {

// Compact inline flat map with lazy unordered_map overflow.
// Optimized for per-command-list caches (average ~1.78 entries/list) so common
// emplace/find/clear cycles perform zero heap allocations or bucket clears while
// supporting unbounded overflow transparently.
template<class Key, class Value, size_t kInlineCapacity = 16u>
class InlineFlatMap {
public:
    using OverflowMap = std::unordered_map<Key, Value>;
    struct NullSafeEndTag {};

    struct ValueProxy {
        Key first;
        Value& second;
        ValueProxy* operator->() noexcept { return this; }
        const ValueProxy* operator->() const noexcept { return this; }
    };

    struct ConstValueProxy {
        Key first;
        const Value& second;
        const ConstValueProxy* operator->() const noexcept { return this; }
    };

    struct Iterator {
        Key key{};
        Value* valuePtr = nullptr;

        bool operator==(const Iterator& other) const noexcept { return valuePtr == other.valuePtr; }
        bool operator!=(const Iterator& other) const noexcept { return valuePtr != other.valuePtr; }
        ValueProxy operator->() const noexcept { return ValueProxy{key, *valuePtr}; }
        ValueProxy operator*() const noexcept { return ValueProxy{key, *valuePtr}; }
    };

    struct ConstIterator {
        Key key{};
        const Value* valuePtr = nullptr;

        bool operator==(const ConstIterator& other) const noexcept { return valuePtr == other.valuePtr; }
        bool operator!=(const ConstIterator& other) const noexcept { return valuePtr != other.valuePtr; }
        ConstValueProxy operator->() const noexcept { return ConstValueProxy{key, *valuePtr}; }
        ConstValueProxy operator*() const noexcept { return ConstValueProxy{key, *valuePtr}; }
    };

    using iterator = Iterator;
    using const_iterator = ConstIterator;

    static Iterator NullEnd() noexcept { return Iterator{}; }

    bool empty() const noexcept
    {
        return inlineCount_ == 0u && (!overflow_ || overflow_->empty());
    }

    size_t size() const noexcept
    {
        return static_cast<size_t>(inlineCount_) + (overflow_ ? overflow_->size() : 0u);
    }

    bool has_overflow() const noexcept
    {
        return overflow_ != nullptr;
    }

    Iterator end() noexcept { return Iterator{}; }
    ConstIterator end() const noexcept { return ConstIterator{}; }

    Iterator find(const Key& key) noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return Iterator{keys_[i], &values_[i]};
            }
        }
        if (overflow_ && !overflow_->empty()) {
            const auto it = overflow_->find(key);
            if (it != overflow_->end()) {
                return Iterator{it->first, &it->second};
            }
        }
        return Iterator{};
    }

    ConstIterator find(const Key& key) const noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return ConstIterator{keys_[i], &values_[i]};
            }
        }
        if (overflow_ && !overflow_->empty()) {
            const auto it = overflow_->find(key);
            if (it != overflow_->end()) {
                return ConstIterator{it->first, &it->second};
            }
        }
        return ConstIterator{};
    }

    bool contains(const Key& key) const noexcept
    {
        return find(key) != end();
    }

    size_t count(const Key& key) const noexcept
    {
        return contains(key) ? 1u : 0u;
    }

    std::pair<Iterator, bool> emplace(const Key& key, const Value& value)
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return {Iterator{keys_[i], &values_[i]}, false};
            }
        }
        if (inlineCount_ < kInlineCapacity) {
            const uint32_t idx = inlineCount_;
            keys_[idx] = key;
            values_[idx] = value;
            ++inlineCount_;
            return {Iterator{keys_[idx], &values_[idx]}, true};
        }
        if (!overflow_) {
            overflow_ = std::make_unique<OverflowMap>();
        }
        auto [it, inserted] = overflow_->emplace(key, value);
        return {Iterator{it->first, &it->second}, inserted};
    }

    std::pair<Iterator, bool> emplace(const Key& key, Value&& value)
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            if (keys_[i] == key) {
                return {Iterator{keys_[i], &values_[i]}, false};
            }
        }
        if (inlineCount_ < kInlineCapacity) {
            const uint32_t idx = inlineCount_;
            keys_[idx] = key;
            values_[idx] = std::move(value);
            ++inlineCount_;
            return {Iterator{keys_[idx], &values_[idx]}, true};
        }
        if (!overflow_) {
            overflow_ = std::make_unique<OverflowMap>();
        }
        auto [it, inserted] = overflow_->emplace(key, std::move(value));
        return {Iterator{it->first, &it->second}, inserted};
    }

    void clear() noexcept
    {
        for (uint32_t i = 0u; i < inlineCount_; ++i) {
            values_[i] = Value{};
            keys_[i] = Key{};
        }
        inlineCount_ = 0u;
        if (overflow_ && !overflow_->empty()) {
            overflow_->clear();
        }
    }

private:
    uint32_t inlineCount_ = 0u;
    std::array<Key, kInlineCapacity> keys_{};
    std::array<Value, kInlineCapacity> values_{};
    std::unique_ptr<OverflowMap> overflow_;
};

} // namespace pc_compat
