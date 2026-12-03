/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "uet_fi.h"
#include "native_ofi_channel.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <rdma/fi_errno.h>
#include <rdma/fi_rma.h>

struct vpp_engine {
	int connection, event;
	void *mapping;
	size_t size;
	void *loan_mapping;
	size_t tx_fragment_size;
	uet_ofi_channel_t *channel;
	uet_ofi_attach_t attach;
	pthread_mutex_t lock;
	void *contexts[UET_OFI_DEPTH];
	const void *submitted_buffers[UET_OFI_DEPTH];
	struct fid_cq *bound_cq;
	uint32_t pending;
	bool endpoint_open;
	bool domain_serialized;
	enum fi_wait_obj wait_mode;
};

bool uet_fi_vpp_selected(void)
{
	const char *backend = getenv("UET_NIC_SHIM");
	return backend && !strcmp(backend, "vpp-native");
}

bool uet_fi_vpp_rma_selected(void)
{
	const char *enable = getenv("UET_VPP_NATIVE_RMA");
	return enable && !strcmp(enable, "1") && uet_fi_vpp_selected();
}

bool uet_fi_vpp_tx_loan_selected(void)
{
	const char *enable = getenv("UET_VPP_NATIVE_TX_LOAN");
	return enable && !strcmp(enable, "1") && uet_fi_vpp_selected();
}

static int vpp_attach(struct vpp_engine *engine)
{
	int fds[3] = { -1, -1, -1 };
	union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(fds))]; } control;
	struct iovec iov = { .iov_base = &engine->attach, .iov_len = sizeof(engine->attach) };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.bytes,
			      .msg_controllen = sizeof(control.bytes) };
	ssize_t n = recvmsg(engine->connection, &msg, MSG_CMSG_CLOEXEC);
	struct cmsghdr *cmsg = n >= 0 ? CMSG_FIRSTHDR(&msg) : NULL;
	if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
	    cmsg->cmsg_len < CMSG_LEN(sizeof(int)) || cmsg->cmsg_len > CMSG_LEN(sizeof(fds)) ||
	    (cmsg->cmsg_len - CMSG_LEN(0)) % sizeof(int))
		return -FI_EIO;
	memcpy(fds, CMSG_DATA(cmsg), cmsg->cmsg_len - CMSG_LEN(0));
	uet_ofi_attach_t *a = &engine->attach;
	bool wait = a->features & UET_OFI_FEATURE_WAIT;
	bool loan = a->features & UET_OFI_FEATURE_TX_LOAN;
	bool request_loan = uet_fi_vpp_tx_loan_selected();
	uint32_t fragment_size = a->features >> UET_OFI_TX_FRAGMENT_SHIFT;
	bool valid_version = (a->version == UET_OFI_VERSION && !fragment_size) ||
		(a->version == UET_OFI_VERSION_SIZED_LOANS && loan &&
		 fragment_size > UET_OFI_TX_FRAGMENT_SIZE && uet_ofi_payload_mtu_valid(fragment_size));
	engine->tx_fragment_size = fragment_size ? fragment_size : UET_OFI_TX_FRAGMENT_SIZE;
	int loan_fd = loan ? fds[1 + wait] : -1;
	struct stat st;
	int rc = -FI_EIO;
	if (n != sizeof(*a) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
	    cmsg->cmsg_len != CMSG_LEN((1 + wait + loan) * sizeof(int)) ||
	    !valid_version || fstat(fds[0], &st) || st.st_size < 0 ||
	    (uet_fi_vpp_rma_selected() && !(a->features & UET_OFI_FEATURE_RMA)) ||
	    (request_loan && !loan) ||
	    a->segment_size > (uint64_t)st.st_size || a->segment_size > SIZE_MAX ||
	    a->offset % _Alignof(uet_ofi_channel_t) || a->offset > a->segment_size ||
	    sizeof(uet_ofi_channel_t) > a->segment_size - a->offset)
		goto out;
	engine->mapping = mmap(NULL, a->segment_size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
	if (engine->mapping == MAP_FAILED) {
		engine->mapping = NULL;
		goto out;
	}
	engine->size = a->segment_size;
	engine->channel = (void *)((char *)engine->mapping + a->offset);
	if (request_loan) {
		if (fstat(loan_fd, &st) || st.st_size < 0 ||
		    a->loan_size < engine->tx_fragment_size ||
		    a->loan_size > (uint64_t)st.st_size || a->loan_size > SIZE_MAX)
			goto out;
		engine->loan_mapping = mmap(NULL, a->loan_size, PROT_READ | PROT_WRITE,
					    MAP_SHARED, loan_fd, 0);
		if (engine->loan_mapping == MAP_FAILED) {
			engine->loan_mapping = NULL;
			goto out;
		}
	}
	if (wait) {
		engine->event = fds[1];
		fds[1] = -1;
	}
	rc = 0;
out:
	for (unsigned i = 0; i < sizeof(fds) / sizeof(*fds); i++)
		if (fds[i] >= 0)
			close(fds[i]);
	return rc;
}

static int vpp_finalize(uet_handle_t handle)
{
	struct vpp_engine *engine = handle;
	if (engine->pending || engine->endpoint_open)
		return -FI_EBUSY;
	if (engine->mapping)
		munmap(engine->mapping, engine->size);
	if (engine->loan_mapping)
		munmap(engine->loan_mapping, engine->attach.loan_size);
	if (engine->event >= 0)
		close(engine->event);
	if (engine->connection >= 0)
		close(engine->connection);
	pthread_mutex_destroy(&engine->lock);
	free(engine);
	return 0;
}

static int vpp_initialize(uet_handle_t *handle)
{
	const char *path = getenv("UET_VPP_NATIVE_SOCKET");
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	if (!path || strlen(path) >= sizeof(address.sun_path))
		return -FI_EINVAL;
	strcpy(address.sun_path, path);
	struct vpp_engine *engine = calloc(1, sizeof(*engine));
	if (!engine)
		return -FI_ENOMEM;
	if (pthread_mutex_init(&engine->lock, NULL)) {
		free(engine);
		return -FI_ENOMEM;
	}
	engine->event = -1;
	engine->connection = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	int rc = -FI_EIO;
	if (engine->connection >= 0 && !connect(engine->connection, (void *)&address, sizeof(address)))
		rc = vpp_attach(engine);
	if (rc) {
		vpp_finalize(engine);
		return rc;
	}
	*handle = engine;
	return 0;
}

static int vpp_getinfo(uet_handle_t handle, struct uet_addr *node,
		       const struct fi_info *hints, struct fi_info **info)
{
	(void)handle;
	(void)node;
	(void)hints;
	*info = fi_allocinfo();
	return *info ? 0 : -FI_ENOMEM;
}

static int vpp_domain(uet_handle_t handle, struct fid_fabric *fabric, struct fi_info *info,
		      struct fid_domain *domain, void *context, uet_eq_callback_t eq,
		      uet_eq_err_callback_t error, uet_domain_handle_t *result)
{
	(void)fabric; (void)domain; (void)context; (void)eq; (void)error;
	struct vpp_engine *engine = handle;
	engine->domain_serialized = info->domain_attr->threading == FI_THREAD_DOMAIN;
	*result = engine;
	return 0;
}

static int vpp_noop(void *handle)
{
	(void)handle;
	return 0;
}

static int vpp_endpoint(uet_domain_handle_t domain, struct fi_info *info, struct fid_ep *ep,
			void *context, uet_ep_handle_t *result)
{
	(void)info; (void)ep; (void)context;
	struct vpp_engine *engine = domain;
	if (engine->endpoint_open)
		return -FI_EBUSY;
	engine->endpoint_open = true;
	*result = engine;
	return 0;
}

static int vpp_ep_close(uet_ep_handle_t ep)
{
	struct vpp_engine *engine = ep;
	pthread_mutex_lock(&engine->lock);
	if (engine->pending) {
		pthread_mutex_unlock(&engine->lock);
		return -FI_EBUSY;
	}
	engine->bound_cq = NULL;
	engine->endpoint_open = false;
	pthread_mutex_unlock(&engine->lock);
	return 0;
}

static int vpp_getname(uet_ep_handle_t ep, struct uet_addr *address)
{
	struct vpp_engine *engine = ep;
	uet_ofi_address_t a = engine->attach.local;
	*address = (struct uet_addr){
		.ver = UET_ADDR_VERSION, .flags = UET_ADDR_FEP_CAP_V | UET_ADDR_FA_V |
			UET_ADDR_PID_ON_FEP_V | UET_ADDR_INDEX_V | UET_ADDR_INITIATOR_V,
		.fep_cap = UET_FEP_CAP_AI_FULL, .fa.v4 = a.ipv4, .pid_on_fep = a.pid,
		.start_index = a.resource, .num_indices = 1, .initiator_id = a.initiator,
	};
	return 0;
}

static int vpp_av_insert(uet_domain_handle_t domain, struct uet_addr *address, uet_addr_handle_t *peer)
{
	struct vpp_engine *engine = domain;
	uet_ofi_address_t a = engine->attach.peer;
	if (uet_addr_is_ipv6(address) || address->fa.v4 != a.ipv4 || address->pid_on_fep != a.pid ||
	    address->start_index != a.resource || address->initiator_id != a.initiator)
		return -FI_EINVAL;
	*peer = engine;
	return 0;
}

static int vpp_bind_cq(uet_ep_handle_t ep, struct fi_cq_attr *attr, struct fid_cq *cq,
		       uint64_t flags, void *context, uet_cq_handle_t *result)
{
	(void)flags; (void)context;
	struct vpp_engine *engine = ep;
	if (attr->format != FI_CQ_FORMAT_TAGGED || attr->size > UET_OFI_DEPTH ||
	    (engine->bound_cq && engine->bound_cq != cq) ||
	    (attr->wait_obj == FI_WAIT_FD && engine->event < 0))
		return -FI_ENOSYS;
	engine->bound_cq = cq;
	engine->wait_mode = attr->wait_obj;
	*result = ep;
	return 0;
}

static inline void vpp_lock_data(struct vpp_engine *engine)
{
	if (!engine->domain_serialized)
		pthread_mutex_lock(&engine->lock);
}

static inline void vpp_unlock_data(struct vpp_engine *engine)
{
	if (!engine->domain_serialized)
		pthread_mutex_unlock(&engine->lock);
}

/* The caller serializes slot lookup with submission and CQ consumption. */
static void *vpp_loan_fragment(struct vpp_engine *engine, uint32_t slot, size_t index)
{
	uint64_t offset = atomic_load_explicit(&engine->channel->loan_offsets[slot][index],
					      memory_order_acquire);
	if (offset > engine->attach.loan_size - engine->tx_fragment_size)
		return NULL;
	return (char *)engine->loan_mapping + offset;
}

static ssize_t vpp_submit(struct vpp_engine *engine, const void *buf, size_t len,
			  void *context, uet_ofi_entry_t entry,
			  const struct iovec *iov, size_t count)
{
	uintptr_t base = (uintptr_t)engine->channel->buffers, ptr = (uintptr_t)buf;
	if (!buf || !len || len > UET_OFI_BUFFER_SIZE)
		return -FI_EINVAL;
	vpp_lock_data(engine);
	uint32_t slot = UET_OFI_DEPTH;
	if (!count && ptr >= base && ptr - base < sizeof(engine->channel->buffers) &&
	    (ptr - base) % UET_OFI_BUFFER_SIZE == 0)
		slot = (ptr - base) / UET_OFI_BUFFER_SIZE;
	else if (engine->loan_mapping && entry.opcode == UET_OFI_SEND &&
		 (count || len <= engine->tx_fragment_size)) {
		for (uint32_t i = 0; i < UET_OFI_DEPTH; i++) {
			if (buf != vpp_loan_fragment(engine, i, 0))
				continue;
			if (engine->pending & (1U << i)) {
				vpp_unlock_data(engine);
				return -FI_EAGAIN;
			}
			size_t j;
			for (j = 1; j < count; j++)
				if (iov[j].iov_base != vpp_loan_fragment(engine, i, j))
					break;
			if (j >= count) {
				slot = i;
				entry.loan = count ? count : 1;
			}
			break;
		}
	}
	if (slot == UET_OFI_DEPTH) {
		vpp_unlock_data(engine);
		return -FI_EINVAL;
	}
	uint32_t bit = 1U << slot;
	entry.slot = slot;
	entry.length = len;
	if ((engine->pending & bit) || !uet_ofi_publish(&engine->channel->submissions,
	    entry)) {
		vpp_unlock_data(engine);
		return -FI_EAGAIN;
	}
	engine->contexts[slot] = context;
	engine->submitted_buffers[slot] = buf;
	engine->pending |= bit;
	vpp_unlock_data(engine);
	return 0;
}

static ssize_t vpp_tsend(uet_ep_handle_t ep, uint32_t job, void *buf, size_t len,
			 uet_mr_handle_t mr, uet_addr_handle_t peer, uint64_t tag, void *context)
{
	(void)job; (void)mr;
	return peer == ep ? vpp_submit(ep, buf, len, context,
		(uet_ofi_entry_t){ .opcode = UET_OFI_SEND, .tag = tag }, NULL, 0) : -FI_EINVAL;
}

static ssize_t vpp_trecv(uet_ep_handle_t ep, uint32_t job, void *buf, size_t len,
			 uet_mr_handle_t mr, uet_addr_handle_t peer, uint64_t tag, uint64_t ignore,
			 void *context)
{
	(void)job; (void)mr;
	return !ignore && (!peer || peer == ep) ?
		vpp_submit(ep, buf, len, context,
			(uet_ofi_entry_t){ .opcode = UET_OFI_RECV, .tag = tag }, NULL, 0) : -FI_ENOSYS;
}

static ssize_t vpp_tsendv(uet_ep_handle_t ep, uint32_t job, const struct iovec *iov,
			  size_t count, uet_mr_handle_t mr, uet_addr_handle_t peer,
			  uint64_t tag, void *context)
{
	if (peer != ep || !iov || !count || count > UET_OFI_TX_FRAGMENTS)
		return -FI_EINVAL;
	if (count == 1)
		return vpp_tsend(ep, job, iov->iov_base, iov->iov_len, mr, peer, tag, context);
	struct vpp_engine *engine = ep;
	size_t mtu = engine->tx_fragment_size;
	size_t len = 0;
	for (size_t i = 0; i < count; i++) {
		if (!iov[i].iov_base || !iov[i].iov_len || iov[i].iov_len > mtu ||
		    (i + 1 < count && iov[i].iov_len != mtu))
			return -FI_EINVAL;
		len += iov[i].iov_len;
	}
	return vpp_submit(ep, iov[0].iov_base, len, context,
		(uet_ofi_entry_t){ .opcode = UET_OFI_SEND, .tag = tag }, iov, count);
}

static ssize_t vpp_trecvv(uet_ep_handle_t ep, uint32_t job, const struct iovec *iov,
			  size_t count, uet_mr_handle_t mr, uet_addr_handle_t peer,
			  uint64_t tag, uint64_t ignore, void *context)
{
	return count == 1 ? vpp_trecv(ep, job, iov->iov_base, iov->iov_len, mr, peer, tag, ignore, context) : -FI_ENOSYS;
}

static uint64_t vpp_cq_flags(uint32_t opcode)
{
	switch (opcode) {
	case UET_OFI_SEND: return FI_TAGGED | FI_SEND;
	case UET_OFI_RECV: return FI_TAGGED | FI_RECV;
	case UET_OFI_READ: return FI_RMA | FI_READ;
	case UET_OFI_WRITE: return FI_RMA | FI_WRITE;
	default: return 0;
	}
}

static ssize_t vpp_cq_read(uet_cq_handle_t cq, void *buf, size_t count)
{
	struct vpp_engine *engine = cq;
	struct fi_cq_tagged_entry *entries = buf;
	uet_ofi_ring_t *ring = &engine->channel->completions;
	size_t n = 0;
	ssize_t rc = -FI_EAGAIN;
	vpp_lock_data(engine);
	if (engine->wait_mode == FI_WAIT_FD) {
		eventfd_t ignored;
		(void)eventfd_read(engine->event, &ignored);
	}
	for (; n < count && uet_ofi_available(ring); n++) {
		uet_ofi_entry_t e = uet_ofi_peek(ring);
		if (e.status) {
			rc = -FI_EAVAIL;
			break;
		}
		if (e.slot >= UET_OFI_DEPTH || !(engine->pending & (1U << e.slot))) {
			rc = -FI_EIO;
			break;
		}
		entries[n] = (struct fi_cq_tagged_entry){
			.op_context = engine->contexts[e.slot], .tag = e.tag, .len = e.length,
			.flags = vpp_cq_flags(e.opcode),
			.buf = (void *)engine->submitted_buffers[e.slot],
		};
		engine->pending &= ~(1U << e.slot);
		uet_ofi_consume(ring);
	}
	if (engine->wait_mode == FI_WAIT_FD && uet_ofi_available(ring))
		(void)eventfd_write(engine->event, 1);
	vpp_unlock_data(engine);
	return n ? (ssize_t)n : rc;
}

static ssize_t vpp_cq_readerr(uet_cq_handle_t cq, struct fi_cq_err_entry *error)
{
	struct vpp_engine *engine = cq;
	uet_ofi_ring_t *ring = &engine->channel->completions;
	ssize_t rc = -FI_EAGAIN;
	vpp_lock_data(engine);
	if (uet_ofi_available(ring)) {
		uet_ofi_entry_t e = uet_ofi_peek(ring);
		if (e.status && e.slot < UET_OFI_DEPTH && (engine->pending & (1U << e.slot))) {
			*error = (struct fi_cq_err_entry){ .op_context = engine->contexts[e.slot],
				.tag = e.tag, .err = -e.status, .prov_errno = -e.status,
				.flags = vpp_cq_flags(e.opcode) };
			engine->pending &= ~(1U << e.slot);
			uet_ofi_consume(ring);
			rc = 1;
		}
	}
	vpp_unlock_data(engine);
	return rc;
}

static uint32_t vpp_source(uet_cq_handle_t cq)
{
	struct vpp_engine *engine = cq;
	return engine->attach.peer.initiator;
}

static int vpp_waitfd(uet_cq_handle_t cq)
{
	struct vpp_engine *engine = cq;
	return engine->wait_mode == FI_WAIT_FD ? engine->event : -FI_ENOSYS;
}

static int vpp_buffer(struct fid_fabric *fid, uint32_t slot, void **buf, size_t *size)
{
	struct uet_fi_fabric *fabric = UET_FI_CONTAINER(fid, struct uet_fi_fabric, fabric_fid);
	struct vpp_engine *engine = fabric->uet;
	if (slot >= UET_OFI_DEPTH || !buf || !size)
		return -FI_EINVAL;
	*buf = engine->channel->buffers[slot];
	*size = UET_OFI_BUFFER_SIZE;
	return 0;
}

static int vpp_tx_loan(struct fid_fabric *fid, uint32_t slot, void **buf, size_t *size)
{
	struct uet_fi_fabric *fabric = UET_FI_CONTAINER(fid, struct uet_fi_fabric, fabric_fid);
	struct vpp_engine *engine = fabric->uet;
	if (!engine->loan_mapping)
		return -FI_ENOSYS;
	if (slot >= UET_OFI_DEPTH || !buf || !size)
		return -FI_EINVAL;
	vpp_lock_data(engine);
	void *fragment = vpp_loan_fragment(engine, slot, 0);
	int rc = 0;
	if (engine->pending & (1U << slot))
		rc = -FI_EBUSY;
	else if (!fragment)
		rc = -FI_EIO;
	else {
		*buf = fragment;
		*size = UET_OFI_TX_LOAN_SIZE;
	}
	vpp_unlock_data(engine);
	return rc;
}

static int vpp_tx_loan_iov(struct fid_fabric *fid, uint32_t slot, size_t len,
			   struct iovec *iov, size_t *count)
{
	struct uet_fi_fabric *fabric = UET_FI_CONTAINER(fid, struct uet_fi_fabric, fabric_fid);
	struct vpp_engine *engine = fabric->uet;
	if (!engine->loan_mapping)
		return -FI_ENOSYS;
	if (slot >= UET_OFI_DEPTH || !len || len > UET_OFI_BUFFER_SIZE || !iov || !count)
		return -FI_EINVAL;
	size_t mtu = engine->tx_fragment_size;
	size_t n = (len + mtu - 1) / mtu;
	if (*count < n) {
		*count = n;
		return -FI_ETOOSMALL;
	}
	vpp_lock_data(engine);
	int rc = engine->pending & (1U << slot) ? -FI_EBUSY : 0;
	for (size_t i = 0; !rc && i < n; i++) {
		void *fragment = vpp_loan_fragment(engine, slot, i);
		if (!fragment) {
			rc = -FI_EIO;
			break;
		}
		size_t size = len < mtu ? len : mtu;
		iov[i] = (struct iovec){ .iov_base = fragment, .iov_len = size };
		len -= size;
	}
	vpp_unlock_data(engine);
	if (!rc)
		*count = n;
	return rc;
}

static int vpp_window(struct fid_fabric *fid, void **buf, size_t *size, uint64_t *key)
{
	struct uet_fi_fabric *fabric = UET_FI_CONTAINER(fid, struct uet_fi_fabric, fabric_fid);
	struct vpp_engine *engine = fabric->uet;
	if (!(engine->attach.features & UET_OFI_FEATURE_RMA))
		return -FI_ENOSYS;
	if (!buf || !size || !key)
		return -FI_EINVAL;
	*buf = engine->channel->rma_window;
	*size = sizeof(engine->channel->rma_window);
	*key = engine->attach.rma_key;
	return 0;
}

int uet_fi_vpp_ops_open(struct fid *fid, const char *name, uint64_t flags, void **ops, void *context)
{
	(void)context;
	struct uet_fi_fabric *fabric = UET_FI_CONTAINER(fid, struct uet_fi_fabric, fabric_fid.fid);
	static struct uet_ofi_buffer_ops buffer_ops = { .size = sizeof(buffer_ops), .buffer = vpp_buffer };
	static struct uet_ofi_rma_ops rma_ops = { .size = sizeof(rma_ops), .window = vpp_window };
	static struct uet_ofi_tx_loan_ops loan_ops = {
		.size = sizeof(loan_ops), .buffer = vpp_tx_loan, .iov = vpp_tx_loan_iov,
	};
	if (!fabric->engine.cq_wait_fd || !name || flags || !ops)
		return -FI_ENOSYS;
	if (!strcmp(name, UET_OFI_BUFFER_OPS))
		*ops = &buffer_ops;
	else if (uet_fi_vpp_rma_selected() && !strcmp(name, UET_OFI_RMA_OPS))
		*ops = &rma_ops;
	else if (!strcmp(name, UET_OFI_TX_LOAN_OPS) && ((struct vpp_engine *)fabric->uet)->loan_mapping)
		*ops = &loan_ops;
	else
		return -FI_ENOSYS;
	return 0;
}

static ssize_t vpp_rma(struct fid_ep *fid, const void *buf, size_t len, void *desc,
			fi_addr_t peer, uint64_t offset, uint64_t key, void *context,
			uint32_t opcode)
{
	struct uet_fi_ep *ep = UET_FI_CONTAINER(fid, struct uet_fi_ep, ep_fid);
	if (!ep->enabled)
		return -FI_EOPBADSTATE;
	if (!ep->av || desc || len > UET_OFI_RMA_WINDOW_SIZE ||
	    offset > UET_OFI_RMA_WINDOW_SIZE - len)
		return -FI_EINVAL;
	struct vpp_engine *engine = ep->uet_ep;
	pthread_rwlock_rdlock(&ep->av->lock);
	struct uet_fi_av_entry *entry = uet_fi_av_get(ep->av, peer);
	ssize_t rc = -FI_EINVAL;
	if (entry && entry->uet_addr == ep->uet_ep)
		rc = vpp_submit(engine, buf, len, context, (uet_ofi_entry_t){
			.opcode = opcode, .remote_offset = offset, .remote_key = key,
		}, NULL, 0);
	pthread_rwlock_unlock(&ep->av->lock);
	return rc;
}

static ssize_t vpp_read(struct fid_ep *ep, void *buf, size_t len, void *desc,
			fi_addr_t peer, uint64_t offset, uint64_t key, void *context)
{
	return vpp_rma(ep, buf, len, desc, peer, offset, key, context, UET_OFI_READ);
}

static ssize_t vpp_write(struct fid_ep *ep, const void *buf, size_t len, void *desc,
			 fi_addr_t peer, uint64_t offset, uint64_t key, void *context)
{
	return vpp_rma(ep, buf, len, desc, peer, offset, key, context, UET_OFI_WRITE);
}

static ssize_t vpp_readv(struct fid_ep *ep, const struct iovec *iov, void **desc, size_t count,
			 fi_addr_t peer, uint64_t offset, uint64_t key, void *context)
{
	return iov && count == 1 ? vpp_read(ep, iov->iov_base, iov->iov_len, desc ? *desc : NULL,
					  peer, offset, key, context) : -FI_EINVAL;
}

static ssize_t vpp_writev(struct fid_ep *ep, const struct iovec *iov, void **desc, size_t count,
			  fi_addr_t peer, uint64_t offset, uint64_t key, void *context)
{
	return iov && count == 1 ? vpp_write(ep, iov->iov_base, iov->iov_len, desc ? *desc : NULL,
					   peer, offset, key, context) : -FI_EINVAL;
}

static ssize_t vpp_rma_msg(struct fid_ep *ep, const struct fi_msg_rma *msg, uint64_t flags,
			   uint32_t opcode)
{
	if (flags & ~FI_COMPLETION)
		return -FI_ENOSYS;
	if (!msg || msg->iov_count != 1 || msg->rma_iov_count != 1 ||
	    !msg->msg_iov || !msg->rma_iov || msg->msg_iov->iov_len != msg->rma_iov->len)
		return -FI_EINVAL;
	return vpp_rma(ep, msg->msg_iov->iov_base, msg->msg_iov->iov_len,
		       msg->desc ? *msg->desc : NULL, msg->addr, msg->rma_iov->addr,
		       msg->rma_iov->key, msg->context, opcode);
}

static ssize_t vpp_readmsg(struct fid_ep *ep, const struct fi_msg_rma *msg, uint64_t flags)
{
	return vpp_rma_msg(ep, msg, flags, UET_OFI_READ);
}

static ssize_t vpp_writemsg(struct fid_ep *ep, const struct fi_msg_rma *msg, uint64_t flags)
{
	return vpp_rma_msg(ep, msg, flags, UET_OFI_WRITE);
}

static ssize_t vpp_inject(struct fid_ep *ep, const void *buf, size_t len,
			  fi_addr_t peer, uint64_t offset, uint64_t key)
{
	(void)ep; (void)buf; (void)len; (void)peer; (void)offset; (void)key;
	return -FI_ENOSYS;
}

static ssize_t vpp_injectdata(struct fid_ep *ep, const void *buf, size_t len, uint64_t data,
			      fi_addr_t peer, uint64_t offset, uint64_t key)
{
	(void)data;
	return vpp_inject(ep, buf, len, peer, offset, key);
}

static ssize_t vpp_writedata(struct fid_ep *ep, const void *buf, size_t len, void *desc,
			     uint64_t data, fi_addr_t peer, uint64_t offset, uint64_t key, void *context)
{
	(void)desc; (void)context;
	return vpp_injectdata(ep, buf, len, data, peer, offset, key);
}

struct fi_ops_rma uet_fi_vpp_rma_ops = {
	.size = sizeof(struct fi_ops_rma),
	.read = vpp_read, .readv = vpp_readv, .readmsg = vpp_readmsg,
	.write = vpp_write, .writev = vpp_writev, .writemsg = vpp_writemsg,
	.inject = vpp_inject, .injectdata = vpp_injectdata, .writedata = vpp_writedata,
};

int uet_fi_vpp_engine(struct uet_fi_engine *engine)
{
	*engine = (struct uet_fi_engine){
		.supports_thread_domain = true,
		.name = "vpp-native", .initialize = vpp_initialize, .finalize = vpp_finalize,
		.getinfo = vpp_getinfo, .domain = vpp_domain, .domain_close = vpp_noop,
		.endpoint = vpp_endpoint, .getname = vpp_getname, .ep_close = vpp_ep_close,
		.ep_bind_cq = vpp_bind_cq, .ep_enable = vpp_noop,
		.cq_read = vpp_cq_read, .cq_read_src_id = vpp_source, .cq_readerr = vpp_cq_readerr,
		.cq_close = vpp_noop, .cq_wait_fd = vpp_waitfd,
		.av_insert = vpp_av_insert, .av_remove = vpp_noop,
		.tsend = vpp_tsend, .tsendv = vpp_tsendv, .trecv = vpp_trecv, .trecvv = vpp_trecvv,
	};
	return 0;
}
