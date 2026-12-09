add_executable(sticky_ai_test
  StickyAiTest.cpp
  ${REPO_ROOT}/src/pocket_daily/ai/AiExchange.cpp
)
target_link_libraries(sticky_ai_test PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)
gtest_discover_tests(sticky_ai_test)
