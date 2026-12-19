#ifndef QNX_COMPAT_GTEST_PROD_H_
#define QNX_COMPAT_GTEST_PROD_H_

#ifndef FRIEND_TEST
#define FRIEND_TEST(test_case_name, test_name) \
    friend class test_case_name##_##test_name##_Test
#endif

#endif
