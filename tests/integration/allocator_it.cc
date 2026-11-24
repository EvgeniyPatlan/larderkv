#include <gtest/gtest.h>

#include "support/it_helpers.h"
#include "support/test_server.h"

namespace larderkv::test {
namespace {

TEST(AllocatorIT, InfoReportsAllocator) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  EXPECT_EQ(InfoString(*c, "server", "mem_allocator"), LARDERKV_EXPECTED_ALLOCATOR);
}

}  // namespace
}  // namespace larderkv::test
