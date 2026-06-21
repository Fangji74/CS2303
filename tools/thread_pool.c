/**
 * thread_pool.c - Student implementation scaffold
 *
 * The public API and queue helpers are fixed. You still need to:
 * - define struct thread_pool
 * - FIFO task-queue operations
 * - choose the shared state and wake-up protocol your pool needs
 * - pool initialization and rollback on failure
 * - worker synchronization and lifecycle
 * - wait / destroy semantics
 *
 * You may add private static helpers in this file.
 */

#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>

#include "task_queue.h"

struct thread_pool {
    pthread_t *threads;
    int worker_count;
    task_queue tasks;

    /*
     * TODO: add the shared state your design needs.
     *
     * A workable design must let submit(), worker threads, wait(), and destroy()
     * agree on:
     * - whether queued work exists,
     * - whether work is currently executing,
     * - whether shutdown has started,
     * - how sleepers are woken when those facts change.
     */

    pthread_mutex_t mutex; // 一个互斥锁保护所有共享状态
    pthread_cond_t work_cond; // 工作条件变量
    pthread_cond_t idle_cond; // 空闲条件变量
    
    int active_tasks; // 正在执行的任务数
    int shutdown; // 关闭标志
    int waiting; // 等待标志
};

void task_queue_init(task_queue *queue) {
    queue->head = NULL;
    queue->tail = NULL;
    queue->count = 0;
}

/* TODO A: append one task at the tail while preserving head/tail/count. */
void task_queue_push(task_queue *queue, task *new_task) {
    // 维护队列不变式
    new_task->next = NULL;
    
    if (queue->head == NULL) {
        // 队列为空
        queue->head = new_task;
        queue->tail = new_task;
    } else {
        queue->tail->next = new_task;
        queue->tail = new_task;
    }
    queue->count++;
}

/* TODO A: pop one task from the head and repair tail when the queue becomes empty. */
task *task_queue_pop(task_queue *queue) {
    // 维护队列不变式
    if (queue->head == NULL) {
        // 队列为空
        return NULL;
    }
    
    task *popped = queue->head;
    queue->head = popped->next;
    queue->count--;
    
    if (queue->head == NULL) {
        // pop后队列为空
        queue->tail = NULL;
    }
    popped->next = NULL;
    return popped;
}

// 丢弃所有排队任务
void task_queue_clear(task_queue *queue) {
    task *next_task;
    while ((next_task = task_queue_pop(queue)) != NULL) {
        free(next_task);
    }
    queue->head = NULL;
    queue->tail = NULL;
    queue->count = 0;
}

/*
 * TODO B: implement the worker loop.
 *
 * Required behavior:
 * - wait while no task is available
 * - exit cleanly after shutdown
 * - do not hold the synchronization lock that protects shared state
 *   while running the task
 * - after shutdown starts, do not begin any new queued task
 * - maintain shared state so wait/destroy semantics work
 */
void *thread_pool_worker_main(void *pool_arg) {
    thread_pool *pool = (thread_pool *)pool_arg;
    
    while (1) {
        // 获取锁
        pthread_mutex_lock(&pool->mutex);
        // 等待任务或shutdown 此处需用while
        while (pool->tasks.head == NULL && !pool->shutdown) {
            pthread_cond_wait(&pool->work_cond, &pool->mutex);
        }
        // 如果队列为空，退出（shutdown可能为1，也可能队列被清空了）
        if (pool->tasks.head == NULL) {
            pthread_mutex_unlock(&pool->mutex);
            break;
        }
        // 取任务执行
        task *t = task_queue_pop(&pool->tasks);
        pool->active_tasks++;
        pthread_mutex_unlock(&pool->mutex);
        // 执行任务时不持锁
        t->task_fn(t->task_arg);
        free(t);
        
        pthread_mutex_lock(&pool->mutex);
        pool->active_tasks--;
        // 空闲时唤醒wait()，注意要检查waiting标志
        if (pool->active_tasks == 0 && pool->tasks.head == NULL && pool->waiting) {
            pthread_cond_signal(&pool->idle_cond);
        }
        pthread_mutex_unlock(&pool->mutex);
    }
    
    return NULL;
}

/*
 * TODO B: create the thread pool.
 *
 * You need:
 * - argument validation
 * - pool / thread-array allocation
 * - queue initialization
 * - initialization of the synchronization state your design needs
 * - worker creation
 * - rollback if any step fails after earlier steps succeeded
 */
 thread_pool *thread_pool_create(int worker_count) {
    // 使用goto cleanup模式
    thread_pool *pool = NULL;
    int i;
    
    // 验证输入
    if (worker_count <= 0) {
        return NULL;
    }
    
    // 分配pool结构体
    pool = calloc(1, sizeof(thread_pool));
    if (pool == NULL) {
        goto error;
    }
    
    // 分配threads数组
    pool->threads = calloc(worker_count, sizeof(pthread_t));
    if (pool->threads == NULL) {
        goto error_free_pool;
    }
    
    // 初始化状态
    pool->worker_count = worker_count;
    pool->active_tasks = 0;
    pool->shutdown = 0;
    pool->waiting = 0;
    
    task_queue_init(&pool->tasks);
    
    // 初始化互斥锁
    if (pthread_mutex_init(&pool->mutex, NULL) != 0) {
        goto error_free_threads;
    }
    
    // 初始化work_cond
    if (pthread_cond_init(&pool->work_cond, NULL) != 0) {
        goto error_destroy_mutex;
    }
    
    // 初始化idle_cond
    if (pthread_cond_init(&pool->idle_cond, NULL) != 0) {
        goto error_destroy_work_cond;
    }
    
    // 创建worker线程
    for (i = 0; i < worker_count; i++) {
        if (pthread_create(&pool->threads[i], NULL, 
                          thread_pool_worker_main, pool) != 0) {
            // 部分线程创建失败 清理已创建线程
            pthread_mutex_lock(&pool->mutex);
            pool->shutdown = 1;
            // 唤醒所有已创建线程 使shutdown可见
            pthread_cond_broadcast(&pool->work_cond);
            pthread_mutex_unlock(&pool->mutex);
            
            // 等待已成功创建的线程退出（thread_pool_worker_main中pthread_cond_wait之后的判断）
            for (int j = 0; j < i; j++) {
                pthread_join(pool->threads[j], NULL);
            }
            goto error_destroy_idle_cond;
        }
    }
    
    // 成功
    return pool;
    
    // 错误处理标签 逆序清理
error_destroy_idle_cond:
    pthread_cond_destroy(&pool->idle_cond);
error_destroy_work_cond:
    pthread_cond_destroy(&pool->work_cond);
error_destroy_mutex:
    pthread_mutex_destroy(&pool->mutex);
error_free_threads:
    free(pool->threads);
error_free_pool:
    free(pool);
error:
    return NULL;
}

/*
 * TODO B: submit a task safely.
 *
 * Required behavior:
 * - reject invalid input
 * - reject a pool that is already shutting down
 * - wake a waiting worker after a successful push
 * - submission may happen from inside a running worker task
 */
int thread_pool_submit(thread_pool *pool, thread_pool_task_fn task_fn, void *task_arg) {
    // 验证输入
    if (pool == NULL || task_fn == NULL) {
        return -1;
    }
    task *new_task = calloc(1, sizeof(task));
    if (new_task == NULL) {
        return -1;
    }
    
    new_task->task_fn = task_fn;
    new_task->task_arg = task_arg;
    new_task->next = NULL;
    
    pthread_mutex_lock(&pool->mutex);
    // 拒绝提交已关闭的pool
    if (pool->shutdown) {
        pthread_mutex_unlock(&pool->mutex);
        free(new_task);
        return -1;
    }
    // 加入队列
    task_queue_push(&pool->tasks, new_task);
    // 唤醒一个等待的worker（使用signal而不是broadcast，一个任务只需一个worker，无需浪费资源全部唤醒）
    pthread_cond_signal(&pool->work_cond);
    pthread_mutex_unlock(&pool->mutex);

    return 0;
}

/*
 * TODO C: block until the pool is idle.
 *
 * Idle means:
 * - the queue is empty
 * - no worker is still executing a task
 */
void thread_pool_wait(thread_pool *pool) {
    if (pool == NULL) {
        return;
    }
    
    pthread_mutex_lock(&pool->mutex);
    // 设置等待标志
    pool->waiting = 1;
    // 线程池空闲要求无正在执行的任务且队列为空 注意pthread_cond_wait使用while
    while (pool->active_tasks > 0 || pool->tasks.count > 0) {
        pthread_cond_wait(&pool->idle_cond, &pool->mutex);
    }
    // 清除等待标志
    pool->waiting = 0;
    pthread_mutex_unlock(&pool->mutex);
}

/*
 * TODO D: destroy the pool.
 *
 * Required behavior:
 * - let already-started tasks finish
 * - drop not-yet-started tasks
 * - free resources after all workers exit
 */
void thread_pool_destroy(thread_pool *pool) {
    if (pool == NULL) {
        return;
    }
    
    pthread_mutex_lock(&pool->mutex);
    // 设置shutdown标志
    pool->shutdown = 1;
    // 丢弃所有排队任务
    task_queue_clear(&pool->tasks);
    pthread_mutex_unlock(&pool->mutex);
    
    // 唤醒所有worker，使shutdown可见
    pthread_cond_broadcast(&pool->work_cond);
    
    // 等待所有worker退出（正在执行的任务会完成）
    for (int i = 0; i < pool->worker_count; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    
    // 清理原语和资源
    pthread_mutex_destroy(&pool->mutex);
    pthread_cond_destroy(&pool->work_cond);
    pthread_cond_destroy(&pool->idle_cond);
    
    free(pool->threads);
    free(pool);
}