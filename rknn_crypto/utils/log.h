#ifndef FACELICENSE_LOG_H
#define FACELICENSE_LOG_H

#include <stdio.h>

#define LOG "jni-lanq-native"  // 这个是自定义的LOG的标识
#define LOGD(...) printf(__VA_ARGS__ ,"\n")
#define LOGI(...) printf(__VA_ARGS__ ,"\n")
#define LOGW(...) printf(__VA_ARGS__ ,"\n")
#define LOGE(...) printf(__VA_ARGS__ ,"\n")
#define LOGF(...) printf(__VA_ARGS__ ,"\n")

#endif