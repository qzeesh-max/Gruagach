#pragma once

#if defined(_WIN32)
#if defined(GRUAGACH_SHARED_BUILD)
#define GRUAGACH_API __declspec(dllexport)
#elif defined(GRUAGACH_SHARED)
#define GRUAGACH_API __declspec(dllimport)
#else
#define GRUAGACH_API
#endif
#else
#if defined(GRUAGACH_SHARED_BUILD) || defined(GRUAGACH_SHARED)
#define GRUAGACH_API __attribute__((visibility("default")))
#else
#define GRUAGACH_API
#endif
#endif
