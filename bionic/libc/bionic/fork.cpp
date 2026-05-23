/*
 * Copyright (C) 2008 The Android Open Source Project
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
 * COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <unistd.h>

#include <android/fdsan.h>

#include "private/bionic_defs.h"
#include "private/bionic_fdtrack.h"
#include "pthread_internal.h"

// _clone_for_fork 函数用于执行实际的进程克隆操作
__BIONIC_WEAK_FOR_NATIVE_BRIDGE_INLINE
int __clone_for_fork() {
  // 获取当前线程的内部结构指针
  pthread_internal_t* self = __get_thread();

  // 使用 clone 系统调用 创建新进程
  // CLONE_CHILD_SETTID 和 CLONE_CHILD_CLEARTID 用于设置和清除子进程的线程 ID
  // SIGCHLD 表示子进程结束时发送 SIGCHLD 信号
  // 其他参数为 NULL, 表示使用默认设置
  int result = clone(nullptr, nullptr, (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | SIGCHLD),
                     nullptr, nullptr, nullptr, &(self->tid));

  // 如果克隆成功(返回值为 0)
  if (result == 0) {
    // Update the cached pid in child, since clone() will not set it directly (as
    // self->tid is updated by the kernel).
    // 在子进程中更新缓存的进程 ID, 因为 clone 系统调用不会直接设置它(但内核会更新 self->tid)
    self->set_cached_pid(gettid());
  }

  return result;
}

// fork 函数用于创建一个新的进程
// 若成功创建子进程, 在子进程中返回 0, 在父进程中返回子进程的进程 ID; 若创建失败, 返回 -1
/*
子进程与父进程的区别:
1. 除了文件锁以外, 其他的锁都会被继承
2. 各自的进程 ID 和父进程 ID 不同
3. 子进程的未决告警被清除
4. 子进程的未决信号集设置为空集

写时拷贝(copy- on-write):
Linux 的 fork() 使用是通过写时拷贝 (copy- on-write) 实现. 写时拷贝是一种可以推迟甚至避免拷贝数据的技术.
内核此时并不复制整个进程的地址空间,而是让父子进程共享同一个地址空间.只用在需要写入的时候才会复制地址空间,
从而使各个进行拥有各自的地址空间.也就是说,资源的复制是在需要写入的时候才会进行,在此之前,只有以只读方式共享.

孤儿进程、僵尸进程:
fork 系统调用之后,父子进程将交替执行,执行顺序不定.如果父进程先退出,子进程还没退出,那么子进程的父进程将变为 init 进程(托孤给了init进程).(注:任何一个进程都必须有父进程)
如果子进程先退出,父进程还没退出,那么子进程必须等到父进程捕获到了子进程的退出状态才真正结束,否则这个时候子进程就成为僵进程(僵尸进程:只保留一些退出信息供父进程查询)

多线程进程的 Fork 调用:
在 POSIX 标准中,fork 的行为是这样的:复制整个用户空间的数据(通常使用 copy-on-write 的策略,所以可以实现的速度很快)以及所有系统对象,然后仅复制当前线程到子进程.
这里:所有父进程中别的线程,到了子进程中都是突然蒸发掉的,假设这么一个环境,在 fork 之前,有一个子线程 lock 了某个锁,获得了对锁的所有权.
fork 以后,在子进程中,所有的额外线程都人间蒸发了.而锁却被正常复制了,在子进程看来,这个锁没有主人,所以没有任何人可以对它解锁.
当子进程想 lock 这个锁时,不再有任何手段可以解开了.程序发生死锁
*/
int fork() {
  __bionic_atfork_run_prepare();

  int result = __clone_for_fork();

  // 如果结果为 0,表示当前处于新创建的子进程中
  if (result == 0) {
    // Disable fdsan and fdtrack post-fork, so we don't falsely trigger on processes that
    // fork, close all of their fds, and then exec.
    // 禁用 fork 后的文件描述符安全检查(fdsan),避免错误触发
    // 对于那些先 fork,然后关闭所有文件描述符并执行 exec 的进程
    android_fdsan_set_error_level(ANDROID_FDSAN_ERROR_LEVEL_DISABLED);
    // 全局禁用文件跟踪(fdtrack)
    android_fdtrack_set_globally_enabled(false);

    // Reset the stack_and_tls VMA name so it doesn't end with a tid from the
    // parent process.
    // 重置栈和线程本地存储(TLS)的虚拟内存区域(VMA)名称,防止使用父进程的 tid
    __set_stack_and_tls_vma_name(true);

    // 在子进程中执行特定的操作
    __bionic_atfork_run_child();
  } else {  // 如果结果不为 0,表示当前处于父进程中
    // 在父进程中执行特定的操作
    __bionic_atfork_run_parent();
  }
  return result;
}
