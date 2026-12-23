/*
 * Copyright (c) 2020 - 2024 Andri Yngvason
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <assert.h>
#include <poll.h>
#include <fcntl.h>
#include <stdbool.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>

#include "aml.h"
#include "backend.h"
#include "sys/queue.h"
#include "thread-pool.h"

#define EXPORT __attribute__((visibility("default")))

#define EVENT_MASK_DEFAULT AML_EVENT_READ

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

enum aml_obj_type {
	AML_OBJ_UNSPEC = 0,
	AML_OBJ_AML,
	AML_OBJ_HANDLER,
	AML_OBJ_TIMER,
	AML_OBJ_TICKER,
	AML_OBJ_SIGNAL,
	AML_OBJ_WORK,
	AML_OBJ_IDLE,
};

struct aml_weak_ref {
	void* obj;
	LIST_ENTRY(aml_weak_ref) link;
};

LIST_HEAD(aml_weak_ref_list, aml_weak_ref);

struct aml_obj {
	enum aml_obj_type type;
	int ref;
	void* userdata;
	aml_free_fn free_fn;
	aml_callback_fn cb;
	unsigned long long id;
	uint32_t n_events;
	struct aml_weak_ref_list weak_refs;

	void* backend_data;

	bool in_dispatch;
	pthread_t dispatch_owner;

	LIST_ENTRY(aml_obj) link;
	TAILQ_ENTRY(aml_obj) event_link;
};

LIST_HEAD(aml_obj_list, aml_obj);
TAILQ_HEAD(aml_obj_queue, aml_obj);

struct aml_handler {
	struct aml_obj obj;

	int fd;
	enum aml_event event_mask;
	atomic_uint revents;

	struct aml* parent;
};

struct aml_timer {
	struct aml_obj obj;

	uint64_t timeout;
	uint64_t deadline;
	bool expired;

	LIST_ENTRY(aml_timer) link;
};

struct aml_ticker {
	struct aml_obj obj;

	uint64_t timeout;
	uint64_t deadline;
	bool expired;

	LIST_ENTRY(aml_timer) link;
};

LIST_HEAD(aml_timer_list, aml_timer);

struct aml_signal {
	struct aml_obj obj;

	int signo;
};

struct aml_work {
	struct aml_obj obj;

	aml_callback_fn work_fn;
};

struct aml_idle {
	struct aml_obj obj;

	uint64_t visited_seq;

	LIST_ENTRY(aml_idle) link;
};

LIST_HEAD(aml_idle_list, aml_idle);

struct aml {
	struct aml_obj obj;

	void* state;
	struct aml_backend backend;

	int self_pipe_rfd, self_pipe_wfd;

	bool do_exit;

	struct aml_obj_list obj_list;
	pthread_mutex_t obj_list_mutex;

	struct aml_timer_list timer_list;
	pthread_mutex_t timer_list_mutex;

	struct aml_idle_list idle_list;
	uint64_t idle_seq;

	struct aml_obj_queue event_queue;
	pthread_mutex_t event_queue_mutex;

	pthread_cond_t dispatch_cond;

	bool have_thread_pool;
};

static struct aml* aml__default = NULL;

static pthread_mutex_t aml__ref_mutex = PTHREAD_MUTEX_INITIALIZER;

extern struct aml_backend implementation;

static struct aml_timer* aml__get_timer_with_earliest_deadline(struct aml* self);

#if defined(GIT_VERSION)
EXPORT const char aml_version[] = GIT_VERSION;
#elif defined(PROJECT_VERSION)
EXPORT const char aml_version[] = PROJECT_VERSION;
#else
EXPORT const char aml_version[] = "UNKNOWN";
#endif

static void aml__free(struct aml* self);

EXPORT
void aml_set_default(struct aml* aml)
{
	aml__default = aml;
}

EXPORT
struct aml* aml_get_default(void)
{
	return aml__default;
}

static int aml__poll(struct aml* self, int timeout)
{
	return self->backend.poll(self->state, timeout);
}

static int aml__add_fd(struct aml* self, struct aml_handler* handler)
{
	return self->backend.add_fd(self->state, handler);
}

static int aml__del_fd(struct aml* self, struct aml_handler* handler)
{
	return self->backend.del_fd(self->state, handler);
}

static int aml__mod_fd(struct aml* self, struct aml_handler* handler)
{
	if (!self->backend.mod_fd) {
		aml__del_fd(self, handler);
		return aml__add_fd(self, handler);
	}

	return self->backend.mod_fd(self->state, handler);
}

static int aml__set_deadline(struct aml* self, uint64_t deadline)
{
	return self->backend.set_deadline(self->state, deadline);
}

static void aml__post_dispatch(struct aml* self)
{
	if (self->backend.post_dispatch)
		self->backend.post_dispatch(self->state);
}

static void aml__dont_block(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void aml__set_cloexec(int fd)
{
	fcntl(fd, F_SETFD, fcntl(fd, F_GETFD, 0) | FD_CLOEXEC);
}

static uint64_t aml__gettime_us(struct aml* self)
{
	struct timespec ts = { 0 };
	clock_gettime(self->backend.clock, &ts);
	return ts.tv_sec * UINT64_C(1000000) + ts.tv_nsec / UINT64_C(1000);
}

static void aml__ref_lock(void)
{
	pthread_mutex_lock(&aml__ref_mutex);
}

static void aml__ref_unlock(void)
{
	pthread_mutex_unlock(&aml__ref_mutex);
}

EXPORT
struct aml_weak_ref* aml_weak_ref_new(void* obj_ptr)
{
	struct aml_obj* obj = obj_ptr;

	struct aml_weak_ref* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj = obj;
	aml__ref_lock();
	LIST_INSERT_HEAD(&obj->weak_refs, self, link);
	aml__ref_unlock();

	return self;
}

EXPORT
void aml_weak_ref_del(struct aml_weak_ref* self)
{
	if (!self)
		return;

	aml__ref_lock();
	if (self->obj)
		LIST_REMOVE(self, link);
	aml__ref_unlock();
	free(self);
}

EXPORT
void* aml_weak_ref_read(struct aml_weak_ref* self)
{
	aml__ref_lock();
	struct aml_obj* obj = self->obj;
	if (obj)
		obj->ref++;
	aml__ref_unlock();
	return obj;
}

static int aml_obj_ref(struct aml_obj* self)
{
	aml__ref_lock();
	assert(self->ref >= 0);
	int ref = self->ref++;
	aml__ref_unlock();
	return ref;
}

static int aml_obj_unref(struct aml_obj* self)
{
	aml__ref_lock();
	int ref = --self->ref;
	aml__ref_unlock();

	assert(ref >= 0);
	if (ref > 0)
		goto done;

	aml__ref_lock();
	while (!LIST_EMPTY(&self->weak_refs)) {
		struct aml_weak_ref* ref = LIST_FIRST(&self->weak_refs);
		ref->obj = NULL;
		LIST_REMOVE(ref, link);
	}
	aml__ref_unlock();

	switch (self->type) {
	case AML_OBJ_AML:
		aml__free((struct aml*)self);
		break;
	case AML_OBJ_HANDLER:
	case AML_OBJ_TIMER:
	case AML_OBJ_TICKER:
	case AML_OBJ_SIGNAL:
	case AML_OBJ_WORK:
	case AML_OBJ_IDLE:
		if (self->free_fn)
			self->free_fn(self->userdata);
		free(self);
		break;
	default:
		abort();
		break;
	}

done:
	return ref;
}

static void* aml_obj_get_userdata(const struct aml_obj* obj)
{
	return obj->userdata;
}

static void aml_obj_set_userdata(struct aml_obj* obj, void* userdata,
		aml_free_fn free_fn)
{
	obj->userdata = userdata;
	obj->free_fn = free_fn;
}

#define X(type, name) \
EXPORT int aml_ ## name ## _ref(struct type* self) \
{ \
	return aml_obj_ref(&self->obj); \
} \
EXPORT int aml_ ## name ## _unref(struct type* self) \
{ \
	return aml_obj_unref(&self->obj); \
} \
EXPORT void aml_ ## name ## _set_userdata(struct type* self, void* ud, \
		aml_free_fn free_fn) \
{ \
	aml_obj_set_userdata(&self->obj, ud, free_fn); \
} \
EXPORT void* aml_ ## name ## _get_userdata(const struct type* self) \
{ \
	return aml_obj_get_userdata(&self->obj); \
}

X(aml, loop)
X(aml_handler, handler)
X(aml_timer, timer)
X(aml_ticker, ticker)
X(aml_signal, signal)
X(aml_work, work)
X(aml_idle, idle)

#undef X

static void on_self_pipe_read(struct aml_handler* handler) {
	struct aml* self = aml_get_userdata(handler);
	assert(self);
	assert(self->self_pipe_rfd == aml_get_fd(handler));

	char dummy[256];
	while (read(self->self_pipe_rfd, dummy, sizeof(dummy)) > 0);
}

static void aml__destroy_self_pipe(void* userdata)
{
	struct aml* self = userdata;

	close(self->self_pipe_rfd);
	close(self->self_pipe_wfd);
}

static int aml__init_self_pipe(struct aml* self)
{
	if (self->backend.interrupt)
		return 0;

	int fds[2];
	if (pipe(fds) < 0)
		return -1;

	aml__dont_block(fds[0]);
	aml__dont_block(fds[1]);

	aml__set_cloexec(fds[0]);
	aml__set_cloexec(fds[1]);

	self->self_pipe_rfd = fds[0];
	self->self_pipe_wfd = fds[1];

	struct aml_handler* handler =
		aml_handler_new(self->self_pipe_rfd, on_self_pipe_read, self,
		                aml__destroy_self_pipe);
	if (!handler)
		goto failure;

	aml_start(self, handler);
	aml_unref(handler);

	return 0;

failure:
	close(fds[1]);
	close(fds[0]);
	return -1;
}

EXPORT
void aml_interrupt(struct aml* self)
{
	if (self->backend.interrupt) {
		self->backend.interrupt(self->state);
		return;
	}

	char one = 1;
	write(self->self_pipe_wfd, &one, sizeof(one));
}

EXPORT
struct aml* aml_new(void)
{
	struct aml* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_AML;
	self->obj.ref = 1;
	LIST_INIT(&self->obj.weak_refs);

	LIST_INIT(&self->obj_list);
	LIST_INIT(&self->timer_list);
	LIST_INIT(&self->idle_list);
	TAILQ_INIT(&self->event_queue);

	pthread_mutex_init(&self->event_queue_mutex, NULL);
	pthread_mutex_init(&self->obj_list_mutex, NULL);
	pthread_mutex_init(&self->timer_list_mutex, NULL);
	pthread_cond_init(&self->dispatch_cond, NULL);

	memcpy(&self->backend, &implementation, sizeof(self->backend));

	if (!self->backend.thread_pool_acquire)
		self->backend.thread_pool_acquire = thread_pool_acquire_default;
	if (!self->backend.thread_pool_release)
		self->backend.thread_pool_release = thread_pool_release_default;
	if (!self->backend.thread_pool_enqueue)
		self->backend.thread_pool_enqueue = thread_pool_enqueue_default;

	self->state = self->backend.new_state(self);
	if (!self->state)
		goto failure;

	if (aml__init_self_pipe(self) < 0)
		goto pipe_failure;

	return self;

pipe_failure:
	self->backend.del_state(self->state);
failure:
	free(self);
	return NULL;
}

static int get_n_processors(void)
{
#ifdef _SC_NPROCESSORS_ONLN
	return sysconf(_SC_NPROCESSORS_ONLN);
#else
	return 4; /* Guess */
#endif
}

EXPORT
int aml_require_workers(struct aml* self, int n)
{
	if (n < 0)
		n = get_n_processors();

	if (self->backend.thread_pool_acquire(self, n) < 0)
		return -1;

	self->have_thread_pool = true;
	return 0;
}

EXPORT
struct aml_handler* aml_handler_new(int fd,
		void (*callback)(struct aml_handler*), void* userdata,
		aml_free_fn free_fn)
{
	struct aml_handler* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_HANDLER;
	self->obj.ref = 1;
	self->obj.userdata = userdata;
	self->obj.free_fn = free_fn;
	self->obj.cb = (void*)callback;
	LIST_INIT(&self->obj.weak_refs);

	self->fd = fd;
	self->event_mask = EVENT_MASK_DEFAULT;

	return self;
}

EXPORT
struct aml_timer* aml_timer_new(uint64_t timeout,
		void (*callback)(struct aml_timer*), void* userdata,
		aml_free_fn free_fn)
{
	struct aml_timer* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_TIMER;
	self->obj.ref = 1;
	self->obj.userdata = userdata;
	self->obj.free_fn = free_fn;
	self->obj.cb = (void*)callback;
	LIST_INIT(&self->obj.weak_refs);

	self->timeout = timeout;

	return self;
}

EXPORT
struct aml_ticker* aml_ticker_new(uint64_t period,
		void (*callback)(struct aml_ticker*),
		void* userdata, aml_free_fn free_fn)
{
	struct aml_timer* timer =
		aml_timer_new(period, (void*)callback, userdata, free_fn);
	timer->obj.type = AML_OBJ_TICKER;
	return (struct aml_ticker*)timer;
}

EXPORT
struct aml_signal* aml_signal_new(int signo,
		void (*callback)(struct aml_signal*), void* userdata,
		aml_free_fn free_fn)
{
	struct aml_signal* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_SIGNAL;
	self->obj.ref = 1;
	self->obj.userdata = userdata;
	self->obj.free_fn = free_fn;
	self->obj.cb = (void*)callback;
	LIST_INIT(&self->obj.weak_refs);

	self->signo = signo;

	return self;
}

EXPORT
struct aml_work* aml_work_new(void (*work_fn)(struct aml_work*),
		void (*callback)(struct aml_work*), void* userdata,
		aml_free_fn free_fn)
{
	struct aml_work* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_WORK;
	self->obj.ref = 1;
	self->obj.userdata = userdata;
	self->obj.free_fn = free_fn;
	self->obj.cb = (void*)callback;
	LIST_INIT(&self->obj.weak_refs);

	self->work_fn = (void*)work_fn;

	return self;
}

EXPORT
struct aml_idle* aml_idle_new(void (*callback)(struct aml_idle*),
		void* userdata, aml_free_fn free_fn)
{
	struct aml_idle* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	self->obj.type = AML_OBJ_IDLE;
	self->obj.ref = 1;
	self->obj.userdata = userdata;
	self->obj.free_fn = free_fn;
	self->obj.cb = (void*)callback;
	LIST_INIT(&self->obj.weak_refs);

	return self;
}

static bool aml__obj_is_single_shot(void* ptr)
{
	struct aml_obj* obj = ptr;
	switch (obj->type) {
	case AML_OBJ_TIMER: /* fallthrough */
	case AML_OBJ_WORK:
		return true;
	default:;
	}
	return false;
}

static bool aml__obj_is_started_unlocked(struct aml* self, void* obj)
{
	struct aml_obj* elem;
	LIST_FOREACH(elem, &self->obj_list, link)
		if (elem == obj)
			return true;

	return false;
}

static bool aml_is_obj_started(struct aml* self, struct aml_obj* obj)
{
	pthread_mutex_lock(&self->obj_list_mutex);
	bool result = aml__obj_is_started_unlocked(self, obj);
	pthread_mutex_unlock(&self->obj_list_mutex);
	return result;
}

static int aml__obj_try_add(struct aml* self, struct aml_obj* obj)
{
	int rc = -1;

	pthread_mutex_lock(&self->obj_list_mutex);

	if (!aml__obj_is_started_unlocked(self, obj)) {
		aml_obj_ref(obj);
		LIST_INSERT_HEAD(&self->obj_list, (struct aml_obj*)obj, link);
		rc = 0;
	}

	pthread_mutex_unlock(&self->obj_list_mutex);

	return rc;
}

static void aml__obj_remove_unlocked(struct aml* self, void* obj)
{
	LIST_REMOVE((struct aml_obj*)obj, link);
	aml_obj_unref(obj);
}

static void aml__obj_remove(struct aml* self, void* obj)
{
	pthread_mutex_lock(&self->obj_list_mutex);
	aml__obj_remove_unlocked(self, obj);
	pthread_mutex_unlock(&self->obj_list_mutex);
}

static int aml__obj_try_remove(struct aml* self, void* obj)
{
	int rc = -1;

	pthread_mutex_lock(&self->obj_list_mutex);

	if (aml__obj_is_started_unlocked(self, obj)) {
		aml__obj_remove_unlocked(self, obj);
		rc = 0;
	}

	pthread_mutex_unlock(&self->obj_list_mutex);

	return rc;
}

static bool aml__dispatch_begin(struct aml* self, struct aml_obj* obj)
{
	bool started;

	pthread_mutex_lock(&self->obj_list_mutex);

	started = !obj->in_dispatch &&
		aml__obj_is_started_unlocked(self, obj);
	if (started) {
		aml_obj_ref(obj);
		obj->in_dispatch = true;
		obj->dispatch_owner = pthread_self();
	}

	pthread_mutex_unlock(&self->obj_list_mutex);

	return started;
}

static void aml__dispatch_end(struct aml* self, struct aml_obj* obj)
{
	pthread_mutex_lock(&self->obj_list_mutex);

	obj->in_dispatch = false;
	pthread_cond_broadcast(&self->dispatch_cond);

	pthread_mutex_unlock(&self->obj_list_mutex);

	aml_obj_unref(obj);
}

/* The wait is skipped when stopping from within the object's own callback,
 * otherwise aml_stop() would deadlock on itself.
 */
static bool aml__wait_for_dispatch(struct aml* self, struct aml_obj* obj)
{
	bool waited = false;

	pthread_mutex_lock(&self->obj_list_mutex);

	while (obj->in_dispatch &&
			!pthread_equal(obj->dispatch_owner, pthread_self())) {
		pthread_cond_wait(&self->dispatch_cond,
				&self->obj_list_mutex);
		waited = true;
	}

	pthread_mutex_unlock(&self->obj_list_mutex);

	return waited;
}

static int aml__start_handler(struct aml* self, struct aml_handler* handler)
{
	if (aml__add_fd(self, handler) < 0)
		return -1;

	handler->parent = self;

	return 0;
}

static int aml__start_timer(struct aml* self, struct aml_timer* timer)
{
	timer->deadline = aml__gettime_us(self) + timer->timeout;
	timer->expired = false;

	pthread_mutex_lock(&self->timer_list_mutex);
	LIST_INSERT_HEAD(&self->timer_list, timer, link);
	pthread_mutex_unlock(&self->timer_list_mutex);

	if (timer->timeout == 0) {
		assert(timer->obj.type != AML_OBJ_TICKER);
		aml_emit(self, timer, 0);
		aml_interrupt(self);
		return 0;
	}

	struct aml_timer* earliest = aml__get_timer_with_earliest_deadline(self);
	if (earliest == timer)
		aml__set_deadline(self, timer->deadline);

	return 0;
}

static int aml__start_signal(struct aml* self, struct aml_signal* sig)
{
	return self->backend.add_signal(self->state, sig);
}

static int aml__start_work(struct aml* self, struct aml_work* work)
{
	return self->backend.thread_pool_enqueue(self, work);
}

static int aml__start_idle(struct aml* self, struct aml_idle* idle)
{
	pthread_mutex_lock(&self->obj_list_mutex);
	idle->visited_seq = self->idle_seq;
	LIST_INSERT_HEAD(&self->idle_list, idle, link);
	pthread_mutex_unlock(&self->obj_list_mutex);
	return 0;
}

static int aml__start_unchecked(struct aml* self, void* obj)
{
	struct aml_obj* head = obj;

	switch (head->type) {
	case AML_OBJ_AML: return -1;
	case AML_OBJ_HANDLER: return aml__start_handler(self, obj);
	case AML_OBJ_TIMER: /* fallthrough */
	case AML_OBJ_TICKER: return aml__start_timer(self, obj);
	case AML_OBJ_SIGNAL: return aml__start_signal(self, obj);
	case AML_OBJ_WORK: return aml__start_work(self, obj);
	case AML_OBJ_IDLE: return aml__start_idle(self, obj);
	case AML_OBJ_UNSPEC: break;
	}

	abort();
	return -1;
}

static int aml_start_obj(struct aml* self, struct aml_obj* obj)
{
	if (aml__obj_try_add(self, obj) < 0)
		return -1;

	if (aml__start_unchecked(self, obj) == 0)
		return 0;

	aml__obj_remove(self, obj);
	return -1;
}

static int aml__stop_handler(struct aml* self, struct aml_handler* handler)
{
	if (aml__del_fd(self, handler) < 0)
		return -1;

	handler->parent = NULL;

	return 0;
}

static int aml__stop_timer(struct aml* self, struct aml_timer* timer)
{
	pthread_mutex_lock(&self->timer_list_mutex);
	LIST_REMOVE(timer, link);
	pthread_mutex_unlock(&self->timer_list_mutex);
	return 0;
}

static int aml__stop_signal(struct aml* self, struct aml_signal* sig)
{
	return self->backend.del_signal(self->state, sig);
}

static int aml__stop_work(struct aml* self, struct aml_work* work)
{
	return 0;
}

static int aml__stop_idle(struct aml* self, struct aml_idle* idle)
{
	pthread_mutex_lock(&self->obj_list_mutex);
	LIST_REMOVE(idle, link);
	pthread_mutex_unlock(&self->obj_list_mutex);
	return 0;
}

static int aml__stop_unchecked(struct aml* self, void* obj)
{
	struct aml_obj* head = obj;

	switch (head->type) {
	case AML_OBJ_AML: return -1;
	case AML_OBJ_HANDLER: return aml__stop_handler(self, obj);
	case AML_OBJ_TIMER: /* fallthrough */
	case AML_OBJ_TICKER: return aml__stop_timer(self, obj);
	case AML_OBJ_SIGNAL: return aml__stop_signal(self, obj);
	case AML_OBJ_WORK: return aml__stop_work(self, obj);
	case AML_OBJ_IDLE: return aml__stop_idle(self, obj);
	case AML_OBJ_UNSPEC: break;
	}

	abort();
	return -1;
}

static int aml_stop_obj(struct aml* self, struct aml_obj* obj)
{
	aml_obj_ref(obj);

	do {
		if (aml__obj_try_remove(self, obj) >= 0)
			aml__stop_unchecked(self, obj);
	} while (aml__wait_for_dispatch(self, obj));

	aml_obj_unref(obj);

	return 0;
}

#define X(type) \
EXPORT int aml_start_ ## type(struct aml* aml, struct aml_ ## type* obj) \
{ \
	return aml_start_obj(aml, &obj->obj); \
} \
EXPORT int aml_stop_ ## type(struct aml* aml, struct aml_ ## type* obj) \
{ \
	return aml_stop_obj(aml, &obj->obj); \
} \
EXPORT bool aml_is_ ## type ## _started(struct aml* aml, struct aml_ ## type* obj) \
{ \
	return aml_is_obj_started(aml, &obj->obj); \
}

X(handler)
X(timer)
X(ticker)
X(signal)
X(work)
X(idle)

#undef X

static struct aml_timer* aml__get_timer_with_earliest_deadline(struct aml* self)
{
	uint64_t deadline = UINT64_MAX;
	struct aml_timer* result = NULL;

	struct aml_timer* timer;

	pthread_mutex_lock(&self->timer_list_mutex);
	LIST_FOREACH(timer, &self->timer_list, link)
		if (!timer->expired && timer->deadline < deadline) {
			deadline = timer->deadline;
			result = timer;
		}
	pthread_mutex_unlock(&self->timer_list_mutex);

	return result;
}

static bool aml__handle_timeout(struct aml* self, uint64_t now)
{
	struct aml_timer* timer = aml__get_timer_with_earliest_deadline(self);
	if (!timer || timer->deadline > now)
		return false;

	aml_emit(self, timer, 0);

	switch (timer->obj.type) {
	case AML_OBJ_TIMER:
		timer->expired = true;
		break;
	case AML_OBJ_TICKER:
		timer->deadline += timer->timeout;
		break;
	default:
		abort();
		break;
	}

	return true;
}

static struct aml_idle* aml__next_idle_dispatch(struct aml* self, uint64_t seq)
{
	struct aml_idle* idle;

	pthread_mutex_lock(&self->obj_list_mutex);

	LIST_FOREACH(idle, &self->idle_list, link) {
		struct aml_obj* obj = &idle->obj;

		if (idle->visited_seq == seq || obj->in_dispatch)
			continue;

		if (!aml__obj_is_started_unlocked(self, obj))
			continue;

		idle->visited_seq = seq;
		aml_obj_ref(obj);
		obj->in_dispatch = true;
		obj->dispatch_owner = pthread_self();
		pthread_mutex_unlock(&self->obj_list_mutex);
		return idle;
	}

	pthread_mutex_unlock(&self->obj_list_mutex);
	return NULL;
}

static void aml__handle_idle(struct aml* self)
{
	pthread_mutex_lock(&self->obj_list_mutex);
	uint64_t seq = ++self->idle_seq;
	pthread_mutex_unlock(&self->obj_list_mutex);

	struct aml_idle* idle;
	while ((idle = aml__next_idle_dispatch(self, seq)) != NULL) {
		if (idle->obj.cb)
			idle->obj.cb(idle);

		aml__dispatch_end(self, &idle->obj);
	}
}

static void aml__handle_event(struct aml* self, struct aml_obj* obj)
{
	/* A reference is kept here in case an object is stopped inside the
	 * callback. We want the object to live until we're done with it.
	 */
	aml_obj_ref(obj);

	if (aml__dispatch_begin(self, obj)) {
		/* Single-shot objects must be stopped before the callback so
		 * that they can be restarted from within the callback.
		 */
		if (aml__obj_is_single_shot(obj))
			aml_stop_obj(self, obj);

		if (obj->cb)
			obj->cb(obj);

		aml__dispatch_end(self, obj);
	}

	if (obj->type == AML_OBJ_HANDLER) {
		struct aml_handler* handler = (struct aml_handler*)obj;
		handler->revents = 0;

		if (self->backend.flags & AML_BACKEND_EDGE_TRIGGERED)
			aml__mod_fd(self, handler);
	}

	aml_obj_unref(obj);
}

/* Might exit earlier than timeout. It's up to the user to check */
EXPORT
int aml_poll(struct aml* self, int64_t timeout_us)
{
	int timeout_ms = (timeout_us == INT64_C(-1))
		? -1 : timeout_us / INT64_C(1000);
	return aml__poll(self, timeout_ms);
}

static struct aml_obj* aml__event_dequeue(struct aml* self)
{
	pthread_mutex_lock(&self->event_queue_mutex);
	struct aml_obj* obj = TAILQ_FIRST(&self->event_queue);
	if (obj && --obj->n_events == 0)
		TAILQ_REMOVE(&self->event_queue, obj, event_link);
	pthread_mutex_unlock(&self->event_queue_mutex);
	return obj;
}

EXPORT
void aml_dispatch(struct aml* self)
{
	uint64_t now = aml__gettime_us(self);
	while (aml__handle_timeout(self, now));

	struct aml_timer* earliest = aml__get_timer_with_earliest_deadline(self);
	if (earliest) {
		assert(earliest->deadline > now);
		aml__set_deadline(self, earliest->deadline);
	}

	sigset_t sig_old, sig_new;
	sigfillset(&sig_new);

	pthread_sigmask(SIG_BLOCK, &sig_new, &sig_old);

	struct aml_obj* obj;
	while ((obj = aml__event_dequeue(self)) != NULL) {
		aml__handle_event(self, obj);
		aml_obj_unref(obj);
	}

	pthread_sigmask(SIG_SETMASK, &sig_old, NULL);

	aml__handle_idle(self);
	aml__post_dispatch(self);
}

EXPORT
int aml_run(struct aml* self)
{
	self->do_exit = false;

	do {
		aml_poll(self, -1);
		aml_dispatch(self);
	} while (!self->do_exit);

	return 0;
}

EXPORT
void aml_exit(struct aml* self)
{
	self->do_exit = true;

	if (self->backend.exit)
		self->backend.exit(self->state);
}

static void aml__free(struct aml* self)
{
	while (!LIST_EMPTY(&self->obj_list)) {
		struct aml_obj* obj = LIST_FIRST(&self->obj_list);

		aml__stop_unchecked(self, obj);
		aml__obj_remove_unlocked(self, obj);
	}

	if (self->have_thread_pool)
		self->backend.thread_pool_release(self);

	self->backend.del_state(self->state);

	while (!TAILQ_EMPTY(&self->event_queue)) {
		struct aml_obj* obj = TAILQ_FIRST(&self->event_queue);
		TAILQ_REMOVE(&self->event_queue, obj, event_link);
		aml_obj_unref(obj);
	}

	pthread_cond_destroy(&self->dispatch_cond);
	pthread_mutex_destroy(&self->timer_list_mutex);
	pthread_mutex_destroy(&self->obj_list_mutex);
	pthread_mutex_destroy(&self->event_queue_mutex);

	free(self);
}

void aml_emit(struct aml* self, void* ptr, uint32_t revents)
{
	struct aml_obj* obj = ptr;

	if (obj->type == AML_OBJ_HANDLER) {
		struct aml_handler* handler = ptr;
		uint32_t old = atomic_fetch_or(&handler->revents, revents);
		if (old != 0)
			return;
	}

	sigset_t sig_old, sig_new;
	sigfillset(&sig_new);

	pthread_sigmask(SIG_BLOCK, &sig_new, &sig_old);
	pthread_mutex_lock(&self->event_queue_mutex);
	if (obj->n_events++ == 0)
		TAILQ_INSERT_TAIL(&self->event_queue, obj, event_link);
	aml_obj_ref(obj);
	pthread_mutex_unlock(&self->event_queue_mutex);
	pthread_sigmask(SIG_SETMASK, &sig_old, NULL);
}

EXPORT
enum aml_event aml_get_event_mask(const struct aml_handler* handler)
{
	return handler->event_mask;
}

EXPORT
void aml_set_event_mask(struct aml_handler* handler, enum aml_event mask)
{
	handler->event_mask = mask;

	if (handler->parent && aml_is_started(handler->parent, handler))
		aml__mod_fd(handler->parent, handler);
}

EXPORT
enum aml_event aml_get_revents(const struct aml_handler* handler)
{
	return handler->revents;
}

EXPORT
int aml_loop_get_fd(const struct aml* self)
{
	return self->backend.get_fd ?
		self->backend.get_fd(self->state) : -1;
}

EXPORT
int aml_handler_get_fd(const struct aml_handler* self)
{
	return self->fd;
}

EXPORT
int aml_get_signo(const struct aml_signal* sig)
{
	return sig->signo;
}

aml_callback_fn aml_get_work_fn(const struct aml_work* work)
{
	return work->work_fn;
}

void* aml_get_backend_data(const void* ptr)
{
	const struct aml_obj* obj = ptr;
	return obj->backend_data;
}

void aml_set_backend_data(void* ptr, void* data)
{
	struct aml_obj* obj = ptr;
	obj->backend_data = data;
}

void* aml_get_backend_state(const struct aml* self)
{
	return self->state;
}

EXPORT
void aml_timer_set_duration(struct aml_timer* self, uint64_t duration)
{
	self->timeout = duration;
}

EXPORT
void aml_ticker_set_duration(struct aml_ticker* self, uint64_t duration)
{
	self->timeout = duration;
}
