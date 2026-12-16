#pragma once

#include <atomic>
#include <memory>
#include <array>

template <typename T>
class TripleBuffer {
public:
    TripleBuffer() {
        m_slots[0] = std::make_unique<T>();
        m_slots[1] = std::make_unique<T>();
        m_slots[2] = std::make_unique<T>();
    }

    // 单生产者和单消费者各持一槽，与中间槽原子交换所有权。避免在读取
    // 最新槽位与占用它之间被覆写，导致旧桌面像素与新帧标记混用。
    int acquireWrite(T*& out) {
        out = m_slots[m_writeSlot].get();
        return m_writeSlot;
    }

    void commitWrite(int slot) {
        m_writeSlot = m_middle.exchange(slot | Published, std::memory_order_acq_rel) & ~Published;
    }

    int getReadSlot(T*& out) {
        if (!(m_middle.load(std::memory_order_acquire) & Published)) return -1;
        m_readSlot = m_middle.exchange(m_readSlot, std::memory_order_acq_rel) & ~Published;
        out = m_slots[m_readSlot].get();
        return m_readSlot;
    }

    int peekReady() const {
        const int middle = m_middle.load(std::memory_order_acquire);
        return (middle & Published) ? (middle & ~Published) : -1;
    }

private:
    std::array<std::unique_ptr<T>, 3> m_slots;
    static constexpr int Published = 4;
    std::atomic<int> m_middle{1};
    int m_writeSlot = 0;
    int m_readSlot = 2;
};
