#include "server/parked_call.h"

#include <utility>

namespace larderkv {

ParkedCall::ParkedCall(std::weak_ptr<ClientLink> link, std::shared_ptr<std::atomic<bool>> cancel)
    : link_(std::move(link)), cancel_(std::move(cancel)) {}

bool ParkedCall::Deliver(std::string reply) {
  if (done_.exchange(true)) return false;
  cancel_->store(true);  // a job still polling stops
  const std::shared_ptr<ClientLink> link = link_.lock();
  if (!link) return false;  // the connection is gone: nobody to answer
  link->DeliverParked(std::move(reply));
  return true;
}

void ParkedCall::Cancel() {
  done_.store(true);
  cancel_->store(true);
}

bool ParkedCall::cancelled() const { return done_.load() || cancel_->load(); }

}  // namespace larderkv
