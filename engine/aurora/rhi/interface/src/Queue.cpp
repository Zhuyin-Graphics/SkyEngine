//
// Aurora RHI Queue base implementation.
//

#include <aurora/rhi/Queue.h>

namespace sky::aurora {

    Queue::Queue(Device &dev) : ownerDevice(dev)
    {
    }

    Queue::~Queue() = default;

} // namespace sky::aurora
