/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <pthread.h>

static void coroutine_fn cross_thread_entry(void *opaque)
{
    int *visits = opaque;

    ++*visits;
    qemu_coroutine_yield();
    ++*visits;
}

static void *cross_thread_enter(void *opaque)
{
    qemu_coroutine_enter(opaque);
    return NULL;
}

static void test_cross_thread(void)
{
    pthread_t thread;
    int visits = 0;
    Coroutine *co = qemu_coroutine_create(cross_thread_entry, &visits);

    qemu_coroutine_enter(co);
    g_assert_cmpint(visits, ==, 1);
    g_assert_cmpint(pthread_create(&thread, NULL, cross_thread_enter, co), ==, 0);
    g_assert_cmpint(pthread_join(thread, NULL), ==, 0);
    g_assert_cmpint(visits, ==, 2);
}
