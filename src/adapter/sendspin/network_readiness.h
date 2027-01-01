// Whether the network is ready, for the SDK's network provider.
//
// The SDK asks in every pass of the main loop, some 200 times a second, and expects a cheap
// answer. Looking at the interfaces takes several system calls, so at() looks at most once per
// interval and repeats the last answer in between. The SDK uses the answer only until its
// listener runs. An old answer can therefore delay the listener by up to one interval, and has
// no effect after that.
#ifndef LIBREECHO_SENDSPIN_NETWORK_READINESS_H
#define LIBREECHO_SENDSPIN_NETWORK_READINESS_H

#include <cstdint>

namespace libreecho::sendspin {

class NetworkReadiness {
public:
    explicit NetworkReadiness(int64_t interval_us) : interval_us_(interval_us) {}

    // `look` returns whether an interface is ready now. now_us is any clock that never goes back.
    template <class Look>
    bool at(int64_t now_us, Look&& look) {
        if (now_us >= next_look_us_) {
            ready_ = look();
            next_look_us_ = now_us + interval_us_;
        }
        return ready_;
    }

private:
    int64_t interval_us_;
    int64_t next_look_us_ = INT64_MIN;  // the first question always looks
    bool ready_ = false;
};

}  // namespace libreecho::sendspin

#endif
