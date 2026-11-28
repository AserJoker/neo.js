// core/FatalExit.h - 致命错误退出（不阻塞自动化流程）
//
// Windows 下 std::abort() 可能触发 CRT/WER 对话框，导致测试、CI 或探针进程
// 卡在弹框上。这里统一先刷新诊断输出，再以非零码直接退出；非 Windows 平台
// 保留 abort() 以便获得 core dump。

#ifndef NEO_CORE_FATAL_EXIT_H
#define NEO_CORE_FATAL_EXIT_H

#include <cstdio>
#include <cstdlib>

namespace neo::core {

// 关闭 Windows CRT 的 abort 消息框与 WER 上报。应在进程早期调用一次。
inline void disableAbortDialog() {
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
}

// 不可恢复的致命错误：刷新输出后退出，避免 Windows 弹框阻塞。
[[noreturn]] inline void fatalExit() {
    std::fflush(stdout);
    std::fflush(stderr);
#ifdef _WIN32
    std::_Exit(1);
#else
    std::abort();
#endif
}

}  // namespace neo::core

#endif  // NEO_CORE_FATAL_EXIT_H
