add_executable(book_progress_test
  BookProgressTest.cpp
  BookCacheIdentityTest.cpp
  ${REPO_ROOT}/src/util/BookProgress.cpp
  ${REPO_ROOT}/src/util/BookCacheIdentity.cpp)
target_include_directories(book_progress_test BEFORE PRIVATE
  stubs ../reading_sync_ble/stubs ../stubs ${REPO_ROOT}/lib/Memory)
target_link_libraries(book_progress_test PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(book_progress_test)
