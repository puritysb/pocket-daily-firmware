add_executable(clipping_store_test
  ClippingStoreTest.cpp
  ${REPO_ROOT}/src/pocket_daily/clippings/ClippingStore.cpp
)
target_link_libraries(clipping_store_test PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)
gtest_discover_tests(clipping_store_test)
