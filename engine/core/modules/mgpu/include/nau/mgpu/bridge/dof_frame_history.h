#pragma once
#include <cstdint>

namespace nau::mgpu::bridge
{
    // Resource ring and N-1 selection. Values stay monotonic across resize/toggle resets.
    class DofFrameHistory
    {
    public:
        static constexpr uint32_t SlotCount = 3;
        uint32_t currentSlot() const { return m_slot; }
        uint64_t nextValue() const { return m_serial + 1; }
        bool hasPrevious() const { return m_previousValue != 0; }
        uint32_t previousSlot() const { return m_previousSlot; }
        uint64_t previousValue() const { return m_previousValue; }
        void commit()
        {
            m_previousSlot = m_slot;
            m_previousValue = ++m_serial;
            m_slot = (m_slot + 1) % SlotCount;
        }
        void invalidate() { m_previousValue = 0; }
    private:
        uint32_t m_slot = 0, m_previousSlot = 0;
        uint64_t m_serial = 0, m_previousValue = 0;
    };
}
