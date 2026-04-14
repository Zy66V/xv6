#ifndef XV6_DEBUG_H
#define XV6_DEBUG_H

// 调试类别按位组织，便于在不同阶段按需打开。
#define DBG_BOOT  (1U << 0)
#define DBG_TRAP  (1U << 1)
#define DBG_VM    (1U << 2)
#define DBG_PROC  (1U << 3)
#define DBG_ALL   (DBG_BOOT + DBG_TRAP + DBG_VM + DBG_PROC)

// 默认关闭全部调试输出，避免影响实验测试。
#ifndef KDEBUG_FLAGS
#define KDEBUG_FLAGS 0U
#endif

#define KDBG(flag, fmt, ...)                                                \
  do {                                                                      \
    if((KDEBUG_FLAGS) & (flag))                                             \
      printf("[dbg] " fmt, ##__VA_ARGS__);                                  \
  } while(0)

#endif
