#pragma once
#include <array>
#include <atomic>

namespace special_dorm {
// Single Game producer / Render consumer (or the reverse). Each side owns its
// slot until an acquire/release exchange transfers it; an unread value coalesces.
template<class T> class UiMailbox {
    std::array<T,3> slots_{};
    std::atomic<unsigned> middle_{1};
    unsigned back_{2},front_{};
public:
    template<class Prepare> void Initialize(Prepare prepare) {
        for(auto& slot:slots_)prepare(slot);
    }
    T& Write() { return slots_[back_]; }
    void Publish() { back_=middle_.exchange(back_|4,std::memory_order_acq_rel)&3; }
    bool Receive() {
        if(!(middle_.load(std::memory_order_acquire)&4))return false;
        front_=middle_.exchange(front_,std::memory_order_acq_rel)&3;
        return true;
    }
    const T& Read() const { return slots_[front_]; }
};
}
