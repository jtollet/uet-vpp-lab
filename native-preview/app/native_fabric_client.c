/* SPDX-License-Identifier: Apache-2.0 */
#include "native_ofi_channel.h"
#include "uet_addr.h"

#include <arpa/inet.h>
#include <poll.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_errno.h>
#include <rdma/fi_rma.h>
#include <rdma/fi_tagged.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
check (bool ok, const char *operation, int rc)
{
  if (!ok)
    {
      fprintf (stderr, "%s failed (%d)\n", operation, rc);
      exit (EXIT_FAILURE);
    }
}

static void
check_status (int actual, int expected, const char *operation)
{
  check (actual == expected, operation, actual);
}

static uint8_t
pattern (uint64_t tag, size_t offset)
{
  return (tag * 11 + offset * 17 + offset / 251) % 251;
}

static void
drain (struct fid_cq *cq, int waitfd, uint8_t *const *buffers, uint64_t base, size_t len,
       bool receive, bool raw, unsigned count, bool expect_error)
{
  uint32_t consumed = 0;
  while (consumed != (1u << count) - 1)
    {
      struct fi_cq_tagged_entry entries[3];
      ssize_t rc = fi_cq_read (cq, entries, sizeof (entries) / sizeof (entries[0]));
      if (rc == -FI_EAGAIN)
        {
          if (waitfd >= 0)
            {
              struct pollfd pfd = { .fd = waitfd, .events = POLLIN };
              int ready = poll (&pfd, 1, 10000);
              check (ready == 1 && (pfd.revents & POLLIN), "wait CQ", ready);
            }
          else
            sched_yield ();
          continue;
        }
      if (rc == -FI_EAVAIL)
        {
          struct fi_cq_err_entry error = { 0 };
          if (fi_cq_readerr (cq, &error, 0) == 1)
            {
              if (expect_error)
                {
                  check (error.op_context == (void *) (uintptr_t) 1 &&
                         error.flags == (FI_TAGGED | FI_SEND) && error.tag == base &&
                         error.err == FI_EIO, "terminal send error", error.err);
                  return;
                }
              fprintf (stderr, "CQ error tag %llu errno %d\n", (unsigned long long) error.tag, error.err);
            }
        }
      check (!expect_error, "expected a failing send", rc);
      check (rc > 0, "fi_cq_read", rc);
      for (ssize_t i = 0; i < rc; i++)
        {
          struct fi_cq_tagged_entry *entry = &entries[i];
          uintptr_t cookie = (uintptr_t) entry->op_context;
          check (cookie >= 1 && cookie <= count, "completion cookie", cookie);
          unsigned slot = cookie - 1;
          uint64_t tag = base + slot;
          check (!(consumed & (1u << slot)) &&
                   entry->flags == (FI_TAGGED | (receive ? FI_RECV : FI_SEND)),
                 "completion direction and uniqueness", slot);
          /* The reference TX CQ reports context and flags. RX also reports data fields. */
          if (receive || !raw)
            check (entry->tag == tag && entry->len == len && entry->buf == buffers[slot],
                   "completion data fields", slot);
          if (receive)
            for (size_t byte = 0; byte < len; byte++)
              check (buffers[slot][byte] == pattern (tag, byte), "receive payload", byte);
          consumed |= 1u << slot;
        }
    }
}

static uint64_t
now_ns (void)
{
  struct timespec ts;
  check_status (clock_gettime (CLOCK_MONOTONIC_RAW, &ts), 0, "clock_gettime");
  return (uint64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void
check_vector_loan (struct fid_fabric *fabric, struct fid_ep *ep, struct fid_cq *cq,
                   fi_addr_t peer, struct uet_ofi_tx_loan_ops *loans, int waitfd,
                   uint64_t tag, size_t len, bool message, bool expect_error)
{
  check (loans && loans->size >= sizeof (*loans) && loans->iov, "TX loan iovec API", 0);
  struct iovec iov[UET_OFI_TX_FRAGMENTS + 1] = { 0 }, replacement[UET_OFI_TX_FRAGMENTS];
  size_t fragments = (len + UET_OFI_TX_FRAGMENT_SIZE - 1) / UET_OFI_TX_FRAGMENT_SIZE;
  size_t n = fragments - 1;
  check_status (loans->iov (fabric, 0, len, iov, &n), -FI_ETOOSMALL, "short loan vector");
  check (n == fragments, "required loan vector length", n);
  check_status (loans->iov (fabric, 0, len, iov, &n), 0, "get TX iov loan");
  size_t offset = 0;
  for (size_t i = 0; i < n; i++)
    {
      uint8_t *buf = iov[i].iov_base;
      size_t part = len - offset > UET_OFI_TX_FRAGMENT_SIZE ? UET_OFI_TX_FRAGMENT_SIZE : len - offset;
      check (iov[i].iov_len == part, "fragment size", i);
      for (size_t b = 0; b < part; b++)
        buf[b] = pattern (tag, offset + b);
      offset += part;
    }
  void *context = (void *) (uintptr_t) 1;
  struct fi_msg_tagged msg = { .msg_iov = iov, .iov_count = n, .addr = peer,
                               .tag = tag, .context = context };
  check_status (fi_tsendv (ep, iov, NULL, UET_OFI_TX_FRAGMENTS + 1, peer, tag, context),
                -FI_EINVAL, "TX IOV limit");
  if (message)
    check_status (fi_tsendmsg (ep, &msg, FI_INJECT), -FI_ENOSYS, "tagged send flag rejection");
  check_status (message ? fi_tsendmsg (ep, &msg, FI_COMPLETION | FI_TRANSMIT_COMPLETE) :
                          fi_tsendv (ep, iov, NULL, n, peer, tag, context), 0, "vectored send");
  size_t capacity = UET_OFI_TX_FRAGMENTS;
  check_status (loans->iov (fabric, 0, len, replacement, &capacity), -FI_EBUSY, "loan owned until CQ");
  uint8_t *first = iov[0].iov_base;
  drain (cq, waitfd, &first, tag, len, false, false, 1, expect_error);
  struct fi_cq_tagged_entry extra;
  check_status (fi_cq_read (cq, &extra, 1), -FI_EAGAIN, "one completion per vector");
  check_status (loans->iov (fabric, 0, len, replacement, &capacity), 0, "get replacement vector");
  check (capacity == n, "replacement fragment count", capacity);
  for (size_t i = 0; i < n; i++)
    for (size_t j = 0; j < n; j++)
      check (replacement[i].iov_base != iov[j].iov_base, "replacement is a fresh buffer", i);
  puts ("verified");
}

static int
compare_samples (const void *a, const void *b)
{
  uint64_t x = *(const uint64_t *) a, y = *(const uint64_t *) b;
  return (x > y) - (x < y);
}

static uint8_t *
send_buffer (struct fid_fabric *fabric, struct uet_ofi_tx_loan_ops *loans,
             uint8_t *ordinary, unsigned slot, size_t len)
{
  if (!loans || len > UET_OFI_TX_LOAN_SIZE)
    return ordinary;
  size_t cap;
  void *buffer;
  check_status (loans->buffer (fabric, slot, &buffer, &cap), 0, "get TX loan");
  check (cap >= len, "TX loan capacity", cap);
  return buffer;
}

typedef struct
{
  unsigned flows, stride;
  uint64_t start_at;
  bool prefill;
} stream_schedule_t;

static uint64_t
stream_tag (uint64_t base, unsigned sequence, stream_schedule_t schedule)
{
  return base + (((uint64_t) (sequence % schedule.flows) * schedule.stride) << 20) +
                sequence / schedule.flows;
}

static void
fill_stream_buffer (uint8_t *buffer, size_t len, const uint8_t expected[][UET_OFI_TX_FRAGMENT_SIZE],
                    unsigned sequence)
{
  for (size_t offset = 0; offset < len; offset += UET_OFI_TX_FRAGMENT_SIZE)
    {
      size_t n = len - offset;
      if (n > UET_OFI_TX_FRAGMENT_SIZE)
        n = UET_OFI_TX_FRAGMENT_SIZE;
      memcpy (buffer + offset, expected[(sequence + offset / UET_OFI_TX_FRAGMENT_SIZE) % 251], n);
    }
}

static void
run_stream (struct fid_fabric *fabric, struct fid_ep *ep, struct fid_cq *cq, fi_addr_t peer,
            uint8_t **buffers, struct uet_ofi_tx_loan_ops *loans, bool receive,
            uint64_t base, size_t len, unsigned depth, unsigned count, stream_schedule_t schedule)
{
  check (len && len <= UET_OFI_BUFFER_SIZE && depth && depth <= UET_OFI_DEPTH &&
           depth % schedule.flows == 0 && count % schedule.flows == 0 &&
           count >= depth && count <= 1000000, "stream parameters", 0);
  uint8_t expected[251][UET_OFI_TX_FRAGMENT_SIZE];
  for (unsigned i = 0; i < 251; i++)
    memset (expected[i], i + 1, sizeof expected[0]);
  if (schedule.prefill && !receive)
    for (unsigned slot = 0; slot < depth; slot++)
      fill_stream_buffer (buffers[slot], len, expected, 0);

  uint64_t *samples = !receive && depth == 1 ? malloc (count * sizeof (*samples)) : NULL;
  if (!receive && depth == 1)
    check (samples != NULL, "latency samples", 0);
  uint32_t active = 0, slots = UINT32_MAX >> (32 - depth);
  uint8_t *used[UET_OFI_DEPTH];
  unsigned inflight[UET_OFI_DEPTH] = { 0 }, submitted[UET_OFI_DEPTH] = { 0 };
  unsigned seq[UET_OFI_DEPTH], posted = 0, done = 0, empty = 0, next_flow = 0;
  const unsigned flow_count = count / schedule.flows, flow_depth = depth / schedule.flows;
  while (schedule.start_at && now_ns () < schedule.start_at)
    sched_yield ();
  uint64_t start = now_ns (), last = start, sent_at = 0;
  while (done < count)
    {
      unsigned blocked = 0;
      while (posted < count && active != slots && blocked < schedule.flows)
        {
          unsigned flow = next_flow;
          if (++next_flow == schedule.flows)
            next_flow = 0;
          if (inflight[flow] == flow_depth || submitted[flow] == flow_count)
            {
              blocked++;
              continue;
            }
          blocked = 0;
          unsigned slot = __builtin_ctz (slots & ~active);
          unsigned seed = submitted[flow];
          unsigned sequence = seed * schedule.flows + flow;
          uint64_t tag = stream_tag (base, sequence, schedule);
          void *context = (void *) (uintptr_t) (slot + 1);
          struct iovec iov[UET_OFI_TX_FRAGMENTS];
          size_t fragments = 0;
          if (loans && len > UET_OFI_TX_LOAN_SIZE)
            {
              check (loans->size >= sizeof (*loans) && loans->iov, "TX loan iovec API", 0);
              fragments = UET_OFI_TX_FRAGMENTS;
              check_status (loans->iov (fabric, slot, len, iov, &fragments), 0, "get TX iov loan");
              used[slot] = iov[0].iov_base;
              size_t offset = 0;
              for (size_t i = 0; i < fragments; i++)
                {
                  fill_stream_buffer (iov[i].iov_base, iov[i].iov_len, expected,
                                      seed + offset / UET_OFI_TX_FRAGMENT_SIZE);
                  offset += iov[i].iov_len;
                }
            }
          else
            {
              used[slot] = send_buffer (fabric, loans, buffers[slot], slot, len);
              if (!receive && !schedule.prefill)
                fill_stream_buffer (used[slot], len, expected, seed);
            }
          if (samples)
            sent_at = now_ns ();
          ssize_t rc;
          if (receive)
            rc = fi_trecv (ep, used[slot], len, NULL, peer, tag, 0, context);
          else if (fragments > 1)
            rc = fi_tsendv (ep, iov, NULL, fragments, peer, tag, context);
          else
            rc = fi_tsend (ep, used[slot], len, NULL, peer, tag, context);
          check (!rc, "stream submit", rc);
          seq[slot] = sequence;
          submitted[flow]++;
          posted++;
          inflight[flow]++;
          active |= 1u << slot;
        }
      if (receive && posted == depth && !done && !empty)
        {
          puts ("posted");
          fflush (stdout);
        }
      struct fi_cq_tagged_entry entries[UET_OFI_DEPTH];
      ssize_t n = fi_cq_read (cq, entries, UET_OFI_DEPTH);
      if (n == -FI_EAGAIN)
        {
          if (!(++empty % 4096))
            check (now_ns () - last < 10000000000ULL, "stream CQ stalled", 0);
          continue;
        }
      if (n == -FI_EAVAIL)
        {
          struct fi_cq_err_entry err = { 0 };
          if (fi_cq_readerr (cq, &err, 0) == 1)
            fprintf (stderr, "stream CQ error %d (provider %d), tag %llu\n", err.err,
                     err.prov_errno, (unsigned long long) err.tag);
        }
      check (n > 0, "stream completion", n);
      last = now_ns ();
      if (samples)
        samples[done] = last - sent_at;
      for (ssize_t i = 0; i < n; i++)
        {
          uintptr_t cookie = (uintptr_t) entries[i].op_context;
          check (cookie && cookie <= depth, "stream completion context", cookie);
          unsigned slot = cookie - 1;
          check ((active & (1u << slot)) && entries[i].tag == stream_tag (base, seq[slot], schedule) &&
                   entries[i].buf == used[slot] && entries[i].len == len &&
                   entries[i].flags == (FI_TAGGED | (receive ? FI_RECV : FI_SEND)),
                 "stream completion fields", slot);
          if (receive)
            for (size_t offset = 0; offset < len; offset += UET_OFI_TX_FRAGMENT_SIZE)
              {
                size_t n = len - offset;
                if (n > UET_OFI_TX_FRAGMENT_SIZE)
                  n = UET_OFI_TX_FRAGMENT_SIZE;
                unsigned seed = schedule.prefill ? 0 : seq[slot] / schedule.flows;
                const uint8_t *wanted = expected[(seed + offset / UET_OFI_TX_FRAGMENT_SIZE) % 251];
                if (memcmp (used[slot] + offset, wanted, n))
                  {
                    size_t byte = 0;
                    while (used[slot][offset + byte] == wanted[byte])
                      byte++;
                    fprintf (stderr, "tag %llu offset %zu expected %u got %u\n",
                             (unsigned long long) entries[i].tag, offset + byte,
                             wanted[byte], used[slot][offset + byte]);
                    check (false, "stream payload", slot);
                  }
              }
          active &= ~(1u << slot);
          inflight[seq[slot] % schedule.flows]--;
        }
      done += n;
    }
  uint64_t p50 = 0, p99 = 0;
  if (samples)
    {
      qsort (samples, count, sizeof (*samples), compare_samples);
      p50 = samples[(count - 1) / 2];
      p99 = samples[(uint64_t) (count - 1) * 99 / 100];
      free (samples);
    }
  printf ("stream %u %llu %llu %llu", done, (unsigned long long) (last - start),
          (unsigned long long) p50, (unsigned long long) p99);
  if (schedule.stride)
    printf (" %llu", (unsigned long long) start);
  putchar ('\n');
}

typedef struct
{
  unsigned first, depth, active, next_flow, posted, completed, eagain, measured, fills;
  unsigned inflight[UET_OFI_DEPTH], submitted[UET_OFI_DEPTH];
  unsigned sequence[UET_OFI_DEPTH];
  uint8_t *used[UET_OFI_DEPTH];
  uint64_t posted_at[UET_OFI_DEPTH], *latencies;
  size_t latency_count;
  uint64_t last;
} duplex_stream_t;

enum { DUPLEX_LATENCY_PERIOD = 1024 };

static uint64_t
duplex_tag (uint64_t base, unsigned sequence, stream_schedule_t schedule, bool upper)
{
  const unsigned tag_span = 1u << 19;
  return stream_tag (base, sequence % (tag_span * schedule.flows), schedule) +
         (upper ? tag_span : 0);
}

static void
submit_duplex (struct fid_fabric *fabric, struct fid_ep *ep, fi_addr_t peer, uint8_t **buffers,
               struct uet_ofi_tx_loan_ops *loans, duplex_stream_t *stream, bool receive,
               uint64_t base, size_t len, unsigned count, stream_schedule_t schedule, bool upper,
               const uint8_t expected[][UET_OFI_TX_FRAGMENT_SIZE])
{
  uint32_t available = stream->depth ? (UINT32_MAX >> (32 - stream->depth)) & ~stream->active : 0;
  unsigned blocked = 0;
  while (available && stream->posted < count && blocked < schedule.flows)
    {
      unsigned flow = stream->next_flow;
      stream->next_flow = (flow + 1) % schedule.flows;
      if (stream->inflight[flow] == stream->depth / schedule.flows ||
          stream->submitted[flow] == count / schedule.flows)
        {
          blocked++;
          continue;
        }
      blocked = 0;
      unsigned index = __builtin_ctz (available), slot = stream->first + index;
      unsigned seed = stream->submitted[flow], sequence = seed * schedule.flows + flow;
      uint64_t tag = duplex_tag (base, sequence, schedule, upper);
      void *context = (void *) (uintptr_t) (slot + 1);
      uint8_t *buffer = buffers[slot];
      bool sample = stream->latencies && (seed + flow) % DUPLEX_LATENCY_PERIOD == 0;
      ssize_t rc;
      if (receive)
        rc = fi_trecv (ep, buffer, len, NULL, peer, tag, 0, context);
      else if (loans)
        {
          struct iovec iov[UET_OFI_TX_FRAGMENTS];
          size_t fragments = UET_OFI_TX_FRAGMENTS, offset = 0;
          check_status (loans->iov (fabric, slot, len, iov, &fragments), 0, "get duplex TX loan");
          buffer = iov[0].iov_base;
          check (!schedule.prefill || fragments == 1, "prefilled duplex SEND requires one TX fragment",
                 fragments);
          /* A replacement loan may arrive after a completion while the NIC
             still owns the previous buffer. Initialize the new payload. */
          if (!schedule.prefill || buffer != stream->used[index])
            {
              for (size_t i = 0; i < fragments; i++)
                {
                  fill_stream_buffer (iov[i].iov_base, iov[i].iov_len, expected,
                                      (schedule.prefill ? 0 : seed) + offset / UET_OFI_TX_FRAGMENT_SIZE);
                  offset += iov[i].iov_len;
                }
              stream->used[index] = buffer;
              stream->fills++;
            }
          if (stream->latencies)
            stream->posted_at[index] = sample ? now_ns () : 0;
          rc = fragments == 1 ? fi_tsend (ep, buffer, len, NULL, peer, tag, context) :
                                fi_tsendv (ep, iov, NULL, fragments, peer, tag, context);
        }
      else
        {
          if (!schedule.prefill || buffer != stream->used[index])
            {
              fill_stream_buffer (buffer, len, expected, schedule.prefill ? 0 : seed);
              stream->used[index] = buffer;
              stream->fills++;
            }
          if (stream->latencies)
            stream->posted_at[index] = sample ? now_ns () : 0;
          rc = fi_tsend (ep, buffer, len, NULL, peer, tag, context);
        }
      if (rc == -FI_EAGAIN)
        {
          stream->eagain++;
          break;
        }
      check (!rc, receive ? "duplex receive submit" : "duplex send submit", rc);
      stream->used[index] = buffer;
      stream->sequence[index] = sequence;
      stream->inflight[flow]++;
      stream->submitted[flow]++;
      stream->posted++;
      stream->active |= 1u << index;
      available &= available - 1;
    }
}

static void
run_duplex (struct fid_fabric *fabric, struct fid_ep *ep, struct fid_cq *cq, fi_addr_t peer,
            uint8_t **buffers, struct uet_ofi_tx_loan_ops *loans, uint64_t base, size_t len,
            unsigned tx_depth, unsigned rx_depth, unsigned per_flow, stream_schedule_t schedule,
            bool upper, uint64_t measure_start, uint64_t measure_end, bool check_payload,
            bool sample_latency)
{
  check (len && len <= UET_OFI_BUFFER_SIZE && tx_depth <= UET_OFI_DEPTH &&
           rx_depth <= UET_OFI_DEPTH - tx_depth &&
           (tx_depth || rx_depth) && tx_depth % schedule.flows == 0 && rx_depth % schedule.flows == 0 &&
           per_flow && per_flow <= UINT32_MAX / schedule.flows,
         "duplex parameters", 0);
  duplex_stream_t tx = { .depth = tx_depth }, rx = { .first = tx_depth, .depth = rx_depth };
  uint8_t expected[251][UET_OFI_TX_FRAGMENT_SIZE];
  for (unsigned i = 0; i < 251; i++)
    memset (expected[i], i + 1, sizeof expected[0]);
  unsigned tx_count = tx_depth ? per_flow * schedule.flows : 0;
  unsigned rx_count = rx_depth ? per_flow * schedule.flows : 0;
  if (sample_latency && tx_count)
    {
      size_t capacity = ((size_t) per_flow / DUPLEX_LATENCY_PERIOD + 1) * schedule.flows;
      tx.latencies = malloc (capacity * sizeof (*tx.latencies));
      check (tx.latencies != NULL, "duplex latency samples", 0);
    }
  submit_duplex (fabric, ep, peer, buffers, NULL, &rx, true, base, len, rx_count, schedule, !upper,
                 expected);
  puts ("armed");
  fflush (stdout);
  while (now_ns () < schedule.start_at)
    sched_yield ();
  uint64_t start = now_ns (), last = start;
  unsigned empty = 0;
  while (tx.completed < tx_count || rx.completed < rx_count)
    {
      submit_duplex (fabric, ep, peer, buffers, NULL, &rx, true, base, len, rx_count, schedule, !upper,
                     expected);
      submit_duplex (fabric, ep, peer, buffers, loans, &tx, false, base, len, tx_count, schedule, upper,
                     expected);
      struct fi_cq_tagged_entry entries[UET_OFI_DEPTH];
      ssize_t n = fi_cq_read (cq, entries, UET_OFI_DEPTH);
      if (n == -FI_EAGAIN)
        {
          if (!(++empty % 4096) && now_ns () - last >= 10000000000ULL)
            {
              fprintf (stderr, "duplex stalled: TX %u/%u RX %u/%u EAGAIN %u/%u\n",
                       tx.completed, tx.posted, rx.completed, rx.posted, tx.eagain, rx.eagain);
              check (false, "duplex CQ stalled", 0);
            }
          continue;
        }
      if (n == -FI_EAVAIL)
        {
          struct fi_cq_err_entry err = { 0 };
          if (fi_cq_readerr (cq, &err, 0) == 1)
            fprintf (stderr, "duplex CQ error %d (provider %d), flags %#llx tag %llu\n",
                     err.err, err.prov_errno, (unsigned long long) err.flags,
                     (unsigned long long) err.tag);
        }
      check (n > 0, "duplex completion", n);
      last = now_ns ();
      for (ssize_t i = 0; i < n; i++)
        {
          bool receive = (entries[i].flags & FI_RECV) != 0;
          duplex_stream_t *stream = receive ? &rx : &tx;
          uintptr_t cookie = (uintptr_t) entries[i].op_context;
          check (cookie > stream->first && cookie <= stream->first + stream->depth,
                 "duplex completion context", cookie);
          unsigned index = cookie - stream->first - 1, seq = stream->sequence[index];
          check ((stream->active & (1u << index)) &&
                   entries[i].tag == duplex_tag (base, seq, schedule, receive ? !upper : upper) &&
                   entries[i].buf == stream->used[index] && entries[i].len == len &&
                   entries[i].flags == (FI_TAGGED | (receive ? FI_RECV : FI_SEND)),
                 "duplex completion fields", cookie);
          if (receive && check_payload)
            for (size_t offset = 0; offset < len; offset += UET_OFI_TX_FRAGMENT_SIZE)
              {
                const size_t n = len - offset < UET_OFI_TX_FRAGMENT_SIZE ?
                                   len - offset : UET_OFI_TX_FRAGMENT_SIZE;
                unsigned seed = (schedule.prefill ? 0 : seq / schedule.flows) +
                                offset / UET_OFI_TX_FRAGMENT_SIZE;
                check (!memcmp (stream->used[index] + offset, expected[seed % 251], n),
                       "duplex payload", seq);
              }
          stream->active &= ~(1u << index);
          stream->inflight[seq % schedule.flows]--;
          stream->completed++;
          stream->last = last;
          bool measured = last >= measure_start && last < measure_end;
          stream->measured += measured;
          if (stream->latencies && stream->posted_at[index] && (measured || !measure_end))
            stream->latencies[stream->latency_count++] = last - stream->posted_at[index];
        }
    }
  uint64_t p99 = 0;
  if (tx.latency_count)
    {
      qsort (tx.latencies, tx.latency_count, sizeof (*tx.latencies), compare_samples);
      p99 = tx.latencies[tx.latency_count - 1 - tx.latency_count / 100];
    }
  free (tx.latencies);
  printf ("duplex %llu %u %u %llu %llu %u %u %u %u %u %zu %llu\n", (unsigned long long) start, tx.completed,
          rx.completed, (unsigned long long) tx.last, (unsigned long long) rx.last, tx.eagain, rx.eagain,
          tx.measured, rx.measured, tx.fills, tx.latency_count, (unsigned long long) p99);
}

static void
run_rma (struct fid_ep *ep, struct fid_cq *cq, fi_addr_t peer, uint8_t **buffers,
         bool read, size_t len, unsigned depth, unsigned count, uint64_t key, uint64_t start_at,
         uint64_t stop_at)
{
  check (len && len <= UET_OFI_BUFFER_SIZE && depth && depth <= UET_OFI_DEPTH &&
           count >= depth && count <= 1000000, "RMA benchmark parameters", 0);
  uint64_t *samples = depth == 1 ? malloc (count * sizeof (*samples)) : NULL;
  if (depth == 1)
    check (samples != NULL, "latency samples", 0);
  uint64_t posted_at = 0;
  uint32_t active = 0, slots = UINT32_MAX >> (32 - depth);
  unsigned posted = 0, done = 0, empty_polls = 0, eagain = 0;
  while (now_ns () < start_at)
    sched_yield ();
  uint64_t start = now_ns (), last_completion = start;
  bool issuing = true;
  while ((issuing && posted < count) || active)
    {
      if (stop_at && last_completion >= stop_at)
        issuing = false;
      while (issuing && posted < count && active != slots)
        {
          unsigned slot = __builtin_ctz (slots & ~active);
          void *context = (void *) (uintptr_t) (slot + 1);
          uint64_t offset = (uint64_t) slot * UET_OFI_BUFFER_SIZE;
          if (samples)
            posted_at = now_ns ();
          ssize_t rc = read ? fi_read (ep, buffers[slot], len, NULL, peer, offset, key, context) :
                              fi_write (ep, buffers[slot], len, NULL, peer, offset, key, context);
          if (rc == -FI_EAGAIN)
            {
              eagain++;
              break;
            }
          check (!rc, read ? "fi_read" : "fi_write", rc);
          active |= 1u << slot;
          posted++;
        }

      struct fi_cq_tagged_entry entries[UET_OFI_DEPTH];
      ssize_t n = fi_cq_read (cq, entries, UET_OFI_DEPTH);
      if (n == -FI_EAGAIN)
        {
          if (!(++empty_polls % 4096))
            check (now_ns () - last_completion < 10000000000, "RMA CQ stalled", 0);
          continue;
        }
      if (n == -FI_EAVAIL)
        {
          struct fi_cq_err_entry error = { 0 };
          if (fi_cq_readerr (cq, &error, 0) == 1)
            fprintf (stderr, "RMA CQ error %d (provider %d) flags %llu\n",
                     error.err, error.prov_errno, (unsigned long long) error.flags);
        }
      check (n > 0 && n <= UET_OFI_DEPTH, "RMA CQ", n);
      last_completion = now_ns ();
      if (samples)
        samples[done] = last_completion - posted_at;
      for (ssize_t i = 0; i < n; i++)
        {
          uintptr_t cookie = (uintptr_t) entries[i].op_context;
          check (cookie >= 1 && cookie <= depth, "RMA CQ context", cookie);
          unsigned slot = cookie - 1;
          check ((active & (1u << slot)) && entries[i].flags == (FI_RMA | (read ? FI_READ : FI_WRITE)) &&
                   entries[i].len == len && entries[i].buf == buffers[slot], "RMA completion", slot);
          active &= ~(1u << slot);
        }
      done += n;
    }
  uint64_t elapsed = last_completion - start;
  uint64_t p50 = 0, p99 = 0;
  if (samples)
    {
      check (done != 0, "latency samples collected", 0);
      qsort (samples, done, sizeof (*samples), compare_samples);
      p50 = samples[(done - 1) / 2];
      p99 = samples[(uint64_t) (done - 1) * 99 / 100];
      free (samples);
    }
  printf ("measured %llu %llu %llu %llu %u %u\n", (unsigned long long) start,
          (unsigned long long) elapsed,
          (unsigned long long) p50, (unsigned long long) p99, eagain, done);
}

static void *
rma_ready (struct fid_fabric *fabric)
{
  struct uet_ofi_rma_ops *ops;
  check_status (fi_open_ops (&fabric->fid, UET_OFI_RMA_OPS, 0, (void **) &ops, NULL), 0,
                "fi_open_ops RMA window");
  void *window;
  uint64_t key;
  size_t size;
  check_status (ops->window (fabric, &window, &size, &key), 0, "RMA window");
  check (size == UET_OFI_RMA_WINDOW_SIZE, "RMA window size", size);
  printf ("ready %llu\n", (unsigned long long) key);
  fflush (stdout);
  return window;
}

static void
rma_commands (struct fid_fabric *fabric, struct fid_ep *ep, struct fid_cq *cq, fi_addr_t peer,
              uint8_t **buffers)
{
  uint8_t *window = rma_ready (fabric);
  char action[16];
  size_t len;
  unsigned depth;
  while (scanf ("%15s %zu %u", action, &len, &depth) == 3)
    {
      check (len && len <= UET_OFI_BUFFER_SIZE && depth && depth <= UET_OFI_DEPTH,
             "RMA command range", 0);
      if (!strcmp (action, "read") || !strcmp (action, "write"))
        {
          unsigned count;
          unsigned long long remote_key, start_at, stop_at;
          check (scanf ("%u %llu %llu %llu", &count, &remote_key, &start_at, &stop_at) == 4,
                 "RMA command", 0);
          run_rma (ep, cq, peer, buffers, action[0] == 'r', len, depth, count, remote_key, start_at,
                   stop_at);
        }
      else
        {
          unsigned seed;
          check (scanf ("%u", &seed) == 1 && seed <= 238, "pattern seed", 0);
          bool target = !strcmp (action, "fill-window") || !strcmp (action, "check-window");
          bool fill = !strcmp (action, "fill-window") || !strcmp (action, "fill-local");
          check (fill || target || !strcmp (action, "check-local"), "pattern command", 0);
          for (unsigned slot = 0; slot < depth; slot++)
            {
              uint8_t *buf = target ? (uint8_t *) window + slot * UET_OFI_BUFFER_SIZE : buffers[slot];
              uint8_t value = seed ? seed + slot : 0;
              if (fill)
                {
                  memset (buf, value, len);
                  if (target && len < UET_OFI_BUFFER_SIZE)
                    buf[len] = 0;
                }
              else
                {
                  for (size_t i = 0; i < len; i++)
                    check (buf[i] == value, "RMA payload", i);
                  if (target && len < UET_OFI_BUFFER_SIZE)
                    check (buf[len] == 0, "RMA window guard", slot);
                }
            }
          puts ("ok");
        }
      fflush (stdout);
    }
}

static void
check_rma_operation (struct fid_ep *ep, struct fid_cq *cq, fi_addr_t peer, uint8_t *buf,
                     const char *operation, size_t len, uint64_t key)
{
  void *context = (void *) (uintptr_t) 1;
  struct iovec iov[2] = { { .iov_base = buf, .iov_len = len } };
  struct fi_rma_iov remote = { .len = len, .key = key };
  struct fi_msg_rma msg = { .msg_iov = iov, .iov_count = 1, .addr = peer,
                           .rma_iov = &remote, .rma_iov_count = 1, .context = context };
  ssize_t rc;
  if (!strcmp (operation, "read"))
    rc = fi_read (ep, buf, len, NULL, peer, 0, key, context);
  else if (!strcmp (operation, "write"))
    rc = fi_write (ep, buf, len, NULL, peer, 0, key, context);
  else if (!strcmp (operation, "readv"))
    {
      check_status (fi_readv (ep, iov, NULL, 2, peer, 0, key, context), -FI_EINVAL, "RMA IOV limit");
      rc = fi_readv (ep, iov, NULL, 1, peer, 0, key, context);
    }
  else if (!strcmp (operation, "writev"))
    rc = fi_writev (ep, iov, NULL, 1, peer, 0, key, context);
  else if (!strcmp (operation, "readmsg"))
    rc = fi_readmsg (ep, &msg, FI_COMPLETION);
  else
    {
      check (!strcmp (operation, "writemsg"), "RMA operation", 0);
      check_status (fi_writemsg (ep, &msg, FI_REMOTE_CQ_DATA), -FI_ENOSYS, "RMA flag rejection");
      rc = fi_writemsg (ep, &msg, FI_COMPLETION);
    }
  check_status (rc, 0, operation);
  struct fi_cq_tagged_entry entry;
  uint64_t deadline = now_ns () + 5000000000ULL;
  do
    rc = fi_cq_read (cq, &entry, 1);
  while (rc == -FI_EAGAIN && now_ns () < deadline);
  check (rc == 1 && entry.op_context == context && entry.len == len && entry.buf == buf &&
         entry.flags == (FI_RMA | (operation[0] == 'r' ? FI_READ : FI_WRITE)), "RMA completion", rc);
  check_status (fi_cq_read (cq, &entry, 1), -FI_EAGAIN, "RMA CQ drained");
  puts ("verified");
}

int
main (int argc, char **argv)
{
  check (argc == 6, "usage: client poll|wait|raw|rma|mixed peer-ip peer-pid peer-ri peer-initiator", argc);
  bool wait = !strcmp (argv[1], "wait");
  bool raw = !strcmp (argv[1], "raw");
  bool rma = !strcmp (argv[1], "rma");
  bool mixed = !strcmp (argv[1], "mixed");
  const char *loan_setting = getenv ("UET_VPP_NATIVE_TX_LOAN");
  bool loan_enabled = !raw && loan_setting && !strcmp (loan_setting, "1");
  check (wait || raw || rma || mixed || !strcmp (argv[1], "poll"), "client mode", 0);
  struct in_addr ipv4;
  check (inet_pton (AF_INET, argv[2], &ipv4) == 1, "peer address", 0);
  struct uet_addr remote = {
    .ver = UET_ADDR_VERSION, .flags = UET_ADDR_FEP_CAP_V | UET_ADDR_FA_V |
      UET_ADDR_PID_ON_FEP_V | UET_ADDR_INDEX_V | UET_ADDR_INITIATOR_V,
    .fep_cap = UET_FEP_CAP_AI_FULL, .fa.v4 = ntohl (ipv4.s_addr),
    .pid_on_fep = strtoul (argv[3], NULL, 10), .start_index = strtoul (argv[4], NULL, 10),
    .num_indices = 1, .initiator_id = strtoul (argv[5], NULL, 10),
  };

  struct fi_info *hints = fi_allocinfo (), *info = NULL;
  check (hints != NULL, "fi_allocinfo", 0);
  hints->caps = rma ? FI_RMA | FI_REMOTE_COMM :
                      FI_TAGGED | FI_REMOTE_COMM | (raw ? 0 : FI_DIRECTED_RECV);
  if (mixed)
    hints->caps |= FI_RMA;
  hints->ep_attr->type = FI_EP_RDM;
  hints->fabric_attr->prov_name = strdup ("uet");
  check (hints->fabric_attr->prov_name != NULL, "provider name", 0);
  int rc = fi_getinfo (FI_VERSION (1, 20), NULL, NULL, 0, hints, &info);
  check (!rc, "fi_getinfo", rc);
  if (!raw)
    {
      size_t limit = loan_enabled && !(info->caps & FI_RMA) ? UET_OFI_TX_FRAGMENTS : 1;
      check (info->tx_attr->iov_limit == limit && info->rx_attr->iov_limit == 1 &&
             info->tx_attr->rma_iov_limit == 1 && info->ep_attr->max_msg_size == UET_OFI_BUFFER_SIZE,
             "advertised IOV limits", 0);
      struct fi_info *unsupported = NULL;
      hints->tx_attr->iov_limit = limit + 1;
      check_status (fi_getinfo (FI_VERSION (1, 20), NULL, NULL, 0, hints, &unsupported), -FI_ENODATA,
                    "reject oversized TX IOV request");
      hints->tx_attr->iov_limit = 0;
    }
  if (mixed)
    {
      uint64_t caps = FI_TAGGED | FI_RMA | FI_SEND | FI_RECV | FI_READ | FI_WRITE;
      check ((info->caps & caps) == caps && !(info->caps & FI_ATOMIC), "mixed endpoint capabilities", 0);
      struct fi_info *unsupported = NULL;
      hints->caps |= FI_ATOMIC;
      check_status (fi_getinfo (FI_VERSION (1, 20), NULL, NULL, 0, hints, &unsupported), -FI_ENODATA,
                    "request for unsupported atomics");
    }
  struct fid_fabric *fabric;
  struct fid_domain *domain;
  struct fid_av *av;
  struct fid_cq *cq;
  struct fid_ep *ep;
  check_status (fi_fabric (info->fabric_attr, &fabric, NULL), 0, "fi_fabric");
  check_status (fi_domain (fabric, info, &domain, NULL), 0, "fi_domain");

  struct uet_ofi_buffer_ops *ops = NULL;
  struct uet_ofi_tx_loan_ops *loans = NULL;
  if (!raw)
    check_status (fi_open_ops (&fabric->fid, UET_OFI_BUFFER_OPS, 0, (void **) &ops, NULL),
                  0, "fi_open_ops shared buffers");
  if (loan_enabled)
    check_status (fi_open_ops (&fabric->fid, UET_OFI_TX_LOAN_OPS, 0, (void **) &loans, NULL),
                  0, "fi_open_ops TX loans");
  uint8_t *buffers[UET_OFI_DEPTH];
  for (uint32_t i = 0; i < UET_OFI_DEPTH; i++)
    {
      if (raw)
        {
          buffers[i] = malloc (UET_OFI_BUFFER_SIZE);
          check (buffers[i] != NULL, "allocate raw peer buffer", 0);
        }
      else
        {
          void *buffer;
          size_t length;
          rc = ops->buffer (fabric, i, &buffer, &length);
          check (!rc && length == UET_OFI_BUFFER_SIZE, "get shared buffer", rc);
          buffers[i] = buffer;
        }
    }

  struct fi_av_attr av_attr = { .type = FI_AV_TABLE, .count = 1 };
  struct fi_cq_attr cq_attr = { .format = FI_CQ_FORMAT_TAGGED, .size = UET_OFI_DEPTH,
                               .wait_obj = wait ? FI_WAIT_FD : FI_WAIT_NONE };
  check_status (fi_av_open (domain, &av_attr, &av, NULL), 0, "fi_av_open");
  check_status (fi_cq_open (domain, &cq_attr, &cq, NULL), 0, "fi_cq_open");
  check_status (fi_endpoint (domain, info, &ep, NULL), 0, "fi_endpoint");
  check_status (fi_ep_bind (ep, &av->fid, 0), 0, "fi_ep_bind AV");
  check_status (fi_ep_bind (ep, &cq->fid, FI_SEND | FI_RECV), 0, "fi_ep_bind CQ");
  fi_addr_t peer;
  check_status (fi_av_insert (av, &remote, 1, &peer, 0, NULL), 1, "fi_av_insert");
  check_status (fi_enable (ep), 0, "fi_enable");
  int waitfd = -1;
  if (wait)
    check_status (fi_control (&cq->fid, FI_GETWAIT, &waitfd), 0, "FI_GETWAIT");

  uint8_t *window = NULL;
  if (rma)
    rma_commands (fabric, ep, cq, peer, buffers);
  else if (mixed)
    {
      check_status (fi_tinject (ep, buffers[0], 1, peer, 1), -FI_ENOSYS, "tagged inject rejection");
      window = rma_ready (fabric);
    }
  else if (raw)
    {
      struct uet_addr local;
      size_t address_length = sizeof (local);
      check_status (fi_getname (&ep->fid, &local, &address_length), 0, "raw fi_getname");
      check (address_length == sizeof (local) && !uet_addr_is_ipv6 (&local), "raw local address", 0);
      printf ("ready %u %u %u\n", local.pid_on_fep, local.start_index, local.initiator_id);
    }
  else
    puts ("ready");
  fflush (stdout);
  char direction[16];
  unsigned long long base;
  size_t len;
  while (!rma && scanf ("%15s %llu %zu", direction, &base, &len) == 3)
    {
      if (mixed && (!strncmp (direction, "read", 4) || !strncmp (direction, "write", 5)))
        {
          check (len && len <= UET_OFI_BUFFER_SIZE, "RMA length", len);
          check_rma_operation (ep, cq, peer, buffers[0], direction, len, base);
          fflush (stdout);
          continue;
        }
      if (mixed && (!strcmp (direction, "fill-window") || !strcmp (direction, "fill-local") ||
                    !strcmp (direction, "check-window") || !strcmp (direction, "check-local")))
        {
          bool fill = direction[0] == 'f';
          uint8_t *buf = strchr (direction, '-')[1] == 'w' ? window : buffers[0];
          check (base <= 255 && len && len <= UET_OFI_BUFFER_SIZE, "RMA pattern arguments", 0);
          for (size_t i = 0; i < len; i++)
            if (fill)
              buf[i] = base;
            else
              check (buf[i] == base, "RMA payload", i);
          puts ("verified");
          fflush (stdout);
          continue;
        }
      bool send_message = !strcmp (direction, "send-message");
      bool vector_error = !strcmp (direction, "send-vec-error");
      if (send_message || vector_error || !strcmp (direction, "send-vector"))
        {
          check (len > UET_OFI_TX_FRAGMENT_SIZE && len <= UET_OFI_BUFFER_SIZE, "vector length", len);
          check_vector_loan (fabric, ep, cq, peer, loans, waitfd, base, len, send_message, vector_error);
          fflush (stdout);
          continue;
        }
      if (!strcmp (direction, "duplex"))
        {
          unsigned tx_depth, rx_depth, per_flow, upper, prefill, verify, latency;
          unsigned long long start_at, measure_start, measure_end;
          stream_schedule_t schedule = { 0 };
          check (!raw && !wait &&
                   scanf ("%u %u %u %u %u %u %llu %llu %llu %u %u %u", &tx_depth, &rx_depth, &per_flow,
                          &schedule.flows, &schedule.stride, &upper, &start_at,
                          &measure_start, &measure_end, &prefill, &verify, &latency) == 12 &&
                   schedule.flows && schedule.flows <= UET_OFI_DEPTH && schedule.stride &&
                   schedule.stride <= 8 && upper <= 1 && prefill <= 1 && verify <= 1 && latency <= 1,
                 "duplex command", 0);
          schedule.start_at = start_at;
          schedule.prefill = prefill;
          run_duplex (fabric, ep, cq, peer, buffers, loans, base, len, tx_depth, rx_depth,
                      per_flow, schedule, upper, measure_start, measure_end, verify, latency);
          fflush (stdout);
          continue;
        }
      bool context_loan = !strcmp (direction, "txctxloan");
      bool loan_stream = context_loan || !strcmp (direction, "loanstream");
      bool prefill = !strcmp (direction, "txctxprefill") || !strcmp (direction, "rxctxprefill");
      bool context_stream = context_loan || prefill || !strcmp (direction, "txcontexts") ||
                            !strcmp (direction, "rxcontexts");
      if (loan_stream || context_stream || !strcmp (direction, "txstream") || !strcmp (direction, "rxstream"))
        {
          unsigned depth, count;
          check (!raw && !wait && (!loan_stream || loans) &&
                 scanf ("%u %u", &depth, &count) == 2, "stream command", 0);
          stream_schedule_t schedule = { .flows = 1, .prefill = prefill };
          if (context_stream)
            {
              unsigned long long at;
              check (scanf ("%u %u %llu", &schedule.flows, &schedule.stride, &at) == 3 &&
                     schedule.flows && schedule.flows <= UET_OFI_DEPTH &&
                     schedule.stride && schedule.stride <= 8,
                     "context schedule", 0);
              schedule.start_at = at;
            }
          run_stream (fabric, ep, cq, peer, buffers, loan_stream ? loans : NULL, direction[0] == 'r',
                      base, len, depth, count, schedule);
          fflush (stdout);
          continue;
        }
      bool receivev = !strcmp (direction, "receive-v");
      bool receivemsg = !strcmp (direction, "receive-msg");
      bool receive = receivev || receivemsg || !strcmp (direction, "receive") ||
                     !strcmp (direction, "receive-one");
      bool expect_error = !strcmp (direction, "send-error");
      bool detach = !strcmp (direction, "send-detach");
      unsigned count = (!strcmp (direction, "send") || !strcmp (direction, "receive")) ?
                         UET_OFI_DEPTH : 1;
      check ((receive || !strcmp (direction, "send") || !strcmp (direction, "send-one") ||
              expect_error || detach) && len && len <= UET_OFI_BUFFER_SIZE,
             "command", 0);
      bool borrow = loans && !receive && len <= UET_OFI_TX_LOAN_SIZE;
      uint8_t *used[UET_OFI_DEPTH];
      for (unsigned i = 0; i < count; i++)
        {
          used[i] = send_buffer (fabric, receive ? NULL : loans, buffers[i], i, len);
          if (!receive)
            for (size_t byte = 0; byte < len; byte++)
              used[i][byte] = pattern (base + i, byte);
          void *context = (void *) (uintptr_t) (i + 1);
          struct iovec iov[2] = { { .iov_base = used[i], .iov_len = len } };
          if (receivev)
            {
              check_status (fi_trecvv (ep, iov, NULL, 2, peer, base + i, 0, context), -FI_ENOSYS,
                            "RX IOV limit");
              rc = fi_trecvv (ep, iov, NULL, 1, peer, base + i, 0, context);
            }
          else if (receivemsg)
            {
              struct fi_msg_tagged msg = { .msg_iov = iov, .iov_count = 1, .addr = peer,
                                           .tag = base + i, .context = context };
              check_status (fi_trecvmsg (ep, &msg, FI_MULTI_RECV), -FI_ENOSYS, "tagged receive flag rejection");
              rc = fi_trecvmsg (ep, &msg, FI_COMPLETION);
            }
          else
            rc = receive ? fi_trecv (ep, used[i], len, NULL, raw ? FI_ADDR_UNSPEC : peer,
                                   base + i, 0, context) :
                         fi_tsend (ep, used[i], len, NULL, peer, base + i, context);
          check (!rc, receive ? "fi_trecv" : "fi_tsend", rc);
        }
      if (receive)
        {
          if (!raw && count == UET_OFI_DEPTH)
            {
              rc = fi_trecv (ep, buffers[0], len, NULL, peer, base, 0, NULL);
              check (rc == -FI_EAGAIN, "receive credits exhausted", rc);
              rc = fi_close (&ep->fid);
              check (rc == -FI_EBUSY, "close with pending receives", rc);
            }
          puts ("posted");
          fflush (stdout);
        }
      if (borrow)
        {
          void *buffer;
          size_t capacity;
          check_status (loans->buffer (fabric, 0, &buffer, &capacity), -FI_EBUSY,
                        "loan owned by provider until CQ");
        }
      if (detach)
        _Exit (EXIT_SUCCESS);
      drain (cq, waitfd, used, base, len, receive, raw, count, expect_error);
      if (borrow)
        for (unsigned i = 0; i < count; i++)
          {
            void *buffer;
            size_t capacity;
            check_status (loans->buffer (fabric, i, &buffer, &capacity), 0,
                          "get replacement loan");
            check (buffer != used[i], "loan replacement allocation", i);
          }
      struct fi_cq_tagged_entry entry;
      check_status (fi_cq_read (cq, &entry, 1), -FI_EAGAIN, "CQ drained");
      puts ("verified");
      fflush (stdout);
    }

  check_status (fi_close (&ep->fid), 0, "close EP");
  check_status (fi_close (&cq->fid), 0, "close CQ");
  check_status (fi_close (&av->fid), 0, "close AV");
  check_status (fi_close (&domain->fid), 0, "close domain");
  check_status (fi_close (&fabric->fid), 0, "close fabric");
  if (raw)
    for (uint32_t i = 0; i < UET_OFI_DEPTH; i++)
      free (buffers[i]);
  fi_freeinfo (info);
  fi_freeinfo (hints);
  return 0;
}
