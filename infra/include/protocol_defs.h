/*
 * RULES
 *  - Every TCP packet is:  [msg_hdr_t][payload of hdr.length bytes]
 *  - All multi-byte integers on the wire are in NETWORK byte order.
 *    Convert with htons/htonl/pack64 when sending, ntohs/ntohl/unpack64
 *    when receiving. Do this in ONE place per message (see proto.c).
 *  - Structs are packed and use fixed-width types only, so every machine
 *    sees the same layout.
 *  - Text fields are fixed-size, NUL-terminated char arrays.
 *  - Variable-length messages = fixed struct, then raw bytes / an array.
 *    The byte count is (hdr.length - sizeof(fixed struct)).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <arpa/inet.h> /* htons, htonl, ntohs, ntohl */

#define DEFAULT_DISCOVERY_PORT 9999
#define DISCOVERY_MAGIC 0x4F534E31u
#define DISCOVERY_TIMEOUT_SEC 2
#define DISCOVERY_RETRIES 3

#define QUEUE_CAPACITY 1024 // Section 4A
#define MAX_ATTEMPTS 3      // Section 4C
#define HEARTBEAT_INTERVAL_SEC 2
#define HEARTBEAT_MISS_SUSPECT 1
#define HEARTBEAT_MISS_DEAD 3
#define SCHED_SILENCE_TIMEOUT_SEC (HEARTBEAT_MISS_DEAD * HEARTBEAT_INTERVAL_SEC)
/* worker: no HEARTBEAT_ACK for
   this long => scheduler lost */
#define SCHED_TICK_SEC 1             // Section 4A: min 1 pass/sec
#define SCHED_POLL_MS 250            // how often the scheduler loop wakes up when idle (worker health is checked each time)
#define HEARTBEAT_GRACE_MS 500       // a heartbeat is "missed" only this long after it was due: absorbs scheduling jitter
#define CRON_TICK_SEC 1              // Section 12
#define OUTPUT_POLL_MS 500           // Section 5B
#define CHECKPOINT_POLL_MS 500       // Section 14
#define LOG_BUFFER_BYTES (64 * 1024) // Section 6
#define MIGRATE_KILL_DELAY_SEC 2     // Section 14
#define AGING_INTERVAL_SEC 10        // Section 4B
#define QUOTA_PERCENT 50             // Section 11

#define NPROC_LIMIT 64    // Section 5A, RLIMIT_NPROC
#define JOB_USER "nobody" // Section 5A
#define JOB_DIR_FMT "/tmp/osn_job_%u"
#define JOB_LOG_NAME "output.log"
#define JOB_CKPT_SUBDIR "checkpoint"
#define JOB_CKPT_FILE "state"

#define CACHE_DIR_DEFAULT "cache" // Section 13
#define DEFAULT_CACHE_MB 512
#define ENV_CACHE_DIR "OSN_CACHE_DIR"
#define ENV_CACHE_SIZE_MB "OSN_CACHE_SIZE_MB"
#define ENV_CHECKPOINT_DIR "OSN_CHECKPOINT_DIR"

#define MAX_USERNAME 32 // 31 chars + NULL
#define MAX_PATH_LEN 256
#define MAX_REASON 128
#define MAX_TEXT 256
#define MAX_DEPS 32
#define HASH_HEX_LEN 41 // SHA-1 hex (40) + NULL

#define MAX_PAYLOAD (1u << 20)        // 1 MiB hard cap per frame
#define BINARY_CHUNK_SIZE (64 * 1024) // file transfers are chunked
#define OUTPUT_CHUNK_SIZE (16 * 1024)
#define MAX_CHECKPOINT_BYTES (64 * 1024)
#define OUTQ_HIGH_WATER_BYTES (4u << 20) // stop queueing chunks above

typedef enum
{
    JOB_QUEUED = 0,
    JOB_RUNNING,
    JOB_COMPLETED,
    JOB_FAILED,
    JOB_CANCELLED,
    JOB_WAITING,
    JOB_LOST,
    JOB_FAILED_PERMANENT
} job_state_t;

typedef enum
{
    WORKER_ALIVE = 0,
    WORKER_SUSPECTED,
    WORKER_DEAD,
    WORKER_DRAINING
} worker_state_t;

typedef enum
{
    ALGO_FIFO = 0,
    ALGO_PRIORITY
} sched_algo_t;

typedef enum
{
    ROLE_WORKER = 1,
    ROLE_CLIENT = 2
} role_t;

// Status/error codes carried in responses
typedef enum
{
    ERR_OK = 0,
    ERR_QUEUE_FULL,
    ERR_BAD_USERNAME,
    ERR_BAD_ARGS,
    ERR_TOO_MANY_DEPS, // client-side token list longer than MAX_DEPS
    ERR_NO_SUCH_JOB,
    ERR_NO_SUCH_GROUP,
    ERR_NO_SUCH_CRON,
    ERR_NOT_RUNNING,    // migrate on a non-RUNNING job
    ERR_BAD_STATE,      // e.g. cancel on a job that already finished
    ERR_NOT_OWNER,      // cancel someone else's job
    ERR_CRON_WITH_DEPS, // -every combined with -depends-on
    ERR_ALREADY_CANCELLED,
    ERR_INTERNAL
} err_code_t;

// Why the scheduler told a worker to kill a job (KILL_JOB)
typedef enum
{
    KILL_CANCEL = 1, // SIGKILL
    KILL_PREEMPT,    // SIGKILL
    KILL_MIGRATE     // SIGTERM, then SIGKILL after 2 s
} kill_reason_t;

// How a job ended, as reported by the worker in JOB_RESULT
typedef enum
{
    END_NORMAL = 0, // exited on its own (exit code / signal valid)
    END_TIMEOUT,    // wall-clock timeout
    END_MEMORY,     // macOS RSS watchdog kill
    END_CANCELLED,
    END_PREEMPTED,
    END_MIGRATED,
    END_START_FAILED // setuid failed, chdir failed, etc.
} end_reason_t;

typedef enum
{
    EV_JOB_RUNNING = 1,
    EV_JOB_COMPLETED,
    EV_JOB_FAILED,
    EV_JOB_CANCELLED,
    EV_JOB_REQUEUED, // LOST->QUEUED, preempted, migrated
    EV_JOB_FAILED_PERMANENT,
    EV_JOB_WAITING_TO_QUEUED,
    EV_WORKER_SUSPECTED,
    EV_WORKER_DEAD,
    EV_CRON_INJECTED,
    EV_WORKER_ALIVE // a SUSPECTED worker is back
} event_kind_t;

// How the binary reaches the worker (ASSIGN_JOB)
typedef enum
{
    BIN_PATH_COMMAND = 0, // bare command in PATH, nothing sent
    BIN_FILE_FOLLOWS,     // BINARY_CHUNKs follow
    BIN_CACHED            // BINARY_CACHED follows
} binary_mode_t;

// msg types
typedef enum
{
    MSG_INVALID = 0,

    // client -> scheduler
    MSG_LOGIN = 100,
    MSG_NODES_REQ,
    MSG_SUBMIT,
    MSG_STATUS_REQ,
    MSG_LOGS_REQ,
    MSG_LOGS_STOP,
    MSG_CANCEL_REQ,
    MSG_MIGRATE_REQ,
    MSG_CRONS_REQ,
    MSG_CANCEL_CRON_REQ,

    // scheduler -> client
    MSG_LOGIN_RESP = 200,
    MSG_SUBMIT_RESP,
    MSG_NODES_RESP,
    MSG_STATUS_RESP,
    MSG_LOG_DATA,
    MSG_LOG_END,
    MSG_GENERIC_RESP, // cancel / migrate / cancel-cron replies
    MSG_CRONS_RESP,
    MSG_EVENT, // unsolicited, req_id = 0

    // worker -> scheduler
    MSG_REGISTER = 300,
    MSG_HEARTBEAT,
    MSG_JOB_STARTED,
    MSG_JOB_OUTPUT,
    MSG_JOB_RESULT,
    MSG_CHECKPOINT_DATA,
    MSG_CACHE_REPORT,
    MSG_NEED_BINARY,
    MSG_DRAIN_NOTIFY,
    MSG_BYE,

    // scheduler -> worker
    MSG_REGISTER_RESP = 400,
    MSG_ASSIGN_JOB,
    MSG_CHECKPOINT_PUSH,
    MSG_BINARY_CHUNK,
    MSG_BINARY_CACHED,
    MSG_KILL_JOB,
    MSG_DRAIN_ACK,
    MSG_HEARTBEAT_ACK // reply to every HEARTBEAT, empty payload
} msg_type_t;

// frame headers
#pragma pack(push, 1)

typedef struct
{
    uint16_t type;   // msg_type_t, network order
    uint32_t req_id; // echoed in the reply; 0 for unsolicited pushes
    uint32_t length; // payload bytes after this header, network order
} msg_hdr_t;

// UDP discovery
typedef struct
{
    uint32_t magic;
    uint8_t role; // role_t
} discover_req_t;

typedef struct
{
    uint32_t magic;
    uint32_t ip;       // IPv4, network order; 0 = use the packet's source
    uint16_t tcp_port; // network order
} discover_reply_t;

// Client -> Scheduler payloads

typedef struct
{
    char username[MAX_USERNAME];
} login_t;

/* NODES_REQ, CRONS_REQ: empty payload */

/*
 * The client parses -depends-on 1,2,g3 into dep_job[] and dep_group[]
 * (at most MAX_DEPS of each; more => client prints ERR_TOO_MANY_DEPS).
 * The scheduler expands groups. The expanded list can be larger than
 * MAX_DEPS, so the scheduler stores it dynamically.
 */
typedef struct
{
    char binary[MAX_PATH_LEN]; /* path or bare command */
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t time_sec;
    uint8_t prio; // 1..3
    uint32_t gpu;
    uint8_t preemptible;
    uint32_t group_id;  /* 0 = none */
    uint32_t every_sec; /* 0 = normal job, >0 = cron template */
    uint8_t n_deps;
    uint32_t dep_job[MAX_DEPS]; /* explicit job ids */
    uint8_t n_dep_groups;
    uint32_t dep_group[MAX_DEPS]; /* g<id> entries */
} submit_t;

typedef struct
{
    uint32_t job_id;
} status_req_t;
typedef struct
{
    uint32_t job_id;
    uint8_t follow;
} logs_req_t;
typedef struct
{
    uint32_t job_id;
} logs_stop_t;
typedef struct
{
    uint32_t job_id;
} cancel_req_t;
typedef struct
{
    uint32_t job_id;
} migrate_req_t;
typedef struct
{
    uint32_t template_id;
} cancel_cron_req_t;

// Scheduler -> Client payloads
typedef struct
{
    uint8_t err; /* err_code_t */
    char message[MAX_TEXT];
} login_resp_t;

typedef struct
{
    uint8_t err; /* ERR_OK or a reason */
    uint32_t id; /* job id, or cron template id */
    uint8_t is_cron;
    uint8_t state;          /* job_state_t (QUEUED or WAITING) */
    uint32_t waiting_total; /* real number of dependencies */
    uint8_t n_waiting_on;   /* entries used in waiting_on[], capped
                               at MAX_DEPS; may be < waiting_total */
    uint32_t waiting_on[MAX_DEPS];
    char message[MAX_TEXT];
} submit_resp_t;

typedef struct
{
    uint32_t id;
    uint8_t state; /* worker_state_t */
    uint32_t cores_free, cores_total;
    uint32_t ram_free_mb, ram_total_mb;
    uint32_t gpu_free, gpu_total;
    uint32_t running_jobs;
} node_info_t;

typedef struct
{
    uint32_t count; /* then node_info_t[count] */
} nodes_resp_t;

typedef struct
{
    uint8_t err; /* ERR_NO_SUCH_JOB if not found */
    uint32_t job_id;
    uint8_t state; /* job_state_t */
    char user[MAX_USERNAME];
    uint32_t worker_id; /* 0 = none */
    uint8_t attempt;
    uint32_t ram_used_mb; /* live, or peak if finished */
    uint32_t ram_limit_mb;
    uint64_t page_faults; /* live, or final if finished */
    uint64_t cpu_time_ms; /* live, or final if finished */
    uint8_t finished;     /* 1 => ram_used_mb is the peak */
    uint32_t ckpt_number; /* 0 = no checkpoint yet */
    uint32_t ckpt_size;
    uint32_t ckpt_age_sec;
    char reason[MAX_REASON]; /* diagnosis if failed */
    uint32_t waiting_total;
    uint8_t n_waiting_on; /* capped at MAX_DEPS */
    uint32_t waiting_on[MAX_DEPS];
} status_resp_t;

/* LOG_DATA payload: log_data_hdr_t then raw bytes */
typedef struct
{
    uint32_t job_id;
} log_data_hdr_t;
/* LOG_END: err = ERR_NO_SUCH_JOB for logs on an unknown job, else ERR_OK */
typedef struct
{
    uint32_t job_id;
    uint8_t err;
} log_end_t;

typedef struct
{
    uint8_t err;
    uint32_t value; /* e.g. checkpoint # for migrate */
    char message[MAX_TEXT];
} generic_resp_t;

typedef struct
{
    uint32_t id;
    uint32_t every_sec;
    uint32_t runs;
    char user[MAX_USERNAME];
    char command[MAX_PATH_LEN];
} cron_info_t;

typedef struct
{
    uint32_t count; /* then cron_info_t[count] */
} crons_resp_t;

typedef struct
{
    uint8_t kind;       /* event_kind_t */
    uint32_t job_id;    /* 0 if not about a job */
    uint32_t worker_id; /* 0 if not about a worker */
    uint8_t attempt;
    char text[MAX_TEXT]; /* ready-to-print line */
} event_t;

// Worker -> Scheduler payloads
typedef struct
{
    char hex[HASH_HEX_LEN];
} sha1_hex_t;

typedef struct
{
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t gpu;
    uint16_t n_hashes; /* then sha1_hex_t[n_hashes] (cache scan) */
} register_req_t;

typedef struct
{
    uint32_t job_id;
    uint64_t page_faults;
    uint64_t cpu_time_ms;
    uint32_t ram_mb;
} job_telemetry_t;

typedef struct
{
    uint8_t cpu_load_pct; /* 0..100 */
    uint16_t running_jobs;
    uint16_t n_jobs; /* then job_telemetry_t[n_jobs] */
} heartbeat_t;

typedef struct
{
    uint32_t job_id;
    uint8_t attempt;
    uint32_t pid;
} job_started_t;

/* JOB_OUTPUT payload: output_hdr_t then raw bytes (same shape as LOG_DATA) */
typedef struct
{
    uint32_t job_id;
    uint8_t attempt;
} output_hdr_t;

typedef struct
{
    uint32_t job_id;
    uint8_t attempt;
    uint8_t outcome;     /* JOB_COMPLETED or JOB_FAILED */
    uint8_t reason;      /* end_reason_t */
    int32_t exit_code;   /* valid if exited normally */
    int32_t term_signal; /* 0 if none */
    uint32_t peak_ram_mb;
    uint64_t page_faults; /* final figures for status */
    uint64_t cpu_time_ms;
    char diagnosis[MAX_REASON]; /* e.g. "Exited with code 127 (...)" */
} job_result_t;

/* CHECKPOINT_DATA / CHECKPOINT_PUSH: header then raw bytes */
typedef struct
{
    uint32_t job_id;
    uint32_t number;
} checkpoint_hdr_t;

typedef struct
{
    uint16_t n_hashes; /* then sha1_hex_t[n_hashes] */
} cache_report_t;
typedef struct
{
    uint32_t job_id;
    char hash[HASH_HEX_LEN];
} need_binary_t;

/* DRAIN_NOTIFY, BYE, DRAIN_ACK, HEARTBEAT_ACK: empty payload */
// Scheduler -> Worker payloads
typedef struct
{
    uint8_t err;
    uint32_t worker_id;
} register_resp_t;

typedef struct
{
    uint32_t job_id;
    uint8_t attempt;
    char command[MAX_PATH_LEN]; /* file name or PATH command */
    uint32_t cores;
    uint32_t ram_mb;
    uint32_t time_sec;
    uint32_t gpu;
    char owner[MAX_USERNAME];
    uint8_t binary_mode;     /* binary_mode_t */
    char hash[HASH_HEX_LEN]; /* valid unless BIN_PATH_COMMAND */
    uint64_t file_size;      /* valid if BIN_FILE_FOLLOWS */
    uint8_t has_checkpoint;  /* CHECKPOINT_PUSH follows */
} assign_job_t;

/* BINARY_CHUNK: binary_chunk_hdr_t then raw bytes */
typedef struct
{
    uint32_t job_id;
    uint64_t offset;
    uint8_t last;
} binary_chunk_hdr_t;

typedef struct
{
    uint32_t job_id;
    char hash[HASH_HEX_LEN];
} binary_cached_t;
typedef struct
{
    uint32_t job_id;
    uint8_t reason; /* kill_reason_t */
} kill_job_t;

#pragma pack(pop)

// Network-order helpers (htonll is not portable)
static inline uint64_t pack64(uint64_t v)
{
    return ((uint64_t)htonl((uint32_t)(v & 0xFFFFFFFFu)) << 32) |
           htonl((uint32_t)(v >> 32));
}
static inline uint64_t unpack64(uint64_t v) { return pack64(v); }

/* Signed 32-bit (exit_code, term_signal) */
static inline uint32_t pack_i32(int32_t v) { return htonl((uint32_t)v); }
static inline int32_t unpack_i32(uint32_t v) { return (int32_t)ntohl(v); }

// Framing API (implemented in infra/src/proto.c)

/* Loop until all n bytes are sent/received. Return 0 on success,
 * -1 on error or (for recv_all) if the peer closed the connection.
 * Must handle partial writes, EINTR, and use MSG_NOSIGNAL / SO_NOSIGPIPE
 * so a dead peer does not kill the process with SIGPIPE. */
int send_all(int fd, const void *buf, size_t n);
int recv_all(int fd, void *buf, size_t n);

/* Send one framed message. Converts header fields to network order.
 * payload may be NULL when len == 0. Thread safety: if several threads
 * write to one fd, the caller must hold a per-connection send mutex. */
int send_msg(int fd, uint16_t type, uint32_t req_id,
             const void *payload, uint32_t len);

/* Send a header+extra-bytes message in one go (fixed struct + raw data). */
int send_msg2(int fd, uint16_t type, uint32_t req_id,
              const void *fixed, uint32_t fixed_len,
              const void *data, uint32_t data_len);

/* BLOCKING receive of one framed message. Use only where blocking is
 * fine (worker/client reader thread). The scheduler's poll() loop must
 * NOT use this: a peer that stalls mid-frame would freeze every other
 * connection. Use frame_extract() instead.
 * Header is returned in host order. Payload is copied into buf
 * (capacity cap). Returns 0 on success, -1 on error / peer closed,
 * -2 if length > cap or > MAX_PAYLOAD (payload left unread, so the
 * stream is desynced: the caller must close the connection). */
int recv_msg(int fd, msg_hdr_t *hdr, void *buf, size_t cap);

/* NON-BLOCKING receive, for poll() loops. Append whatever read() gives
 * you to a per-connection buffer (capacity >= sizeof(msg_hdr_t) +
 * MAX_PAYLOAD), then call this until it returns 0.
 *   returns 1  a full frame is at the start of buf: *hdr is in host
 *              order, *payload points into buf, *consumed is the total
 *              frame size to drop from the front of buf.
 *   returns 0  need more bytes.
 *  returns -1  protocol error (length > MAX_PAYLOAD): close the connection. */
int frame_extract(const uint8_t *buf, size_t len, msg_hdr_t *hdr,
                  const uint8_t **payload, size_t *consumed);

/* Per-connection output queue (implemented in infra/src/outq.c)       */
/* Lets the poll() loop queue a reply (or a 30 MB binary, chunk by
 * chunk) and flush it when the socket is writable, instead of blocking
 * in send_all. Register POLLOUT only while outq_pending() > 0.
 * Stop queueing BINARY_CHUNKs while pending > OUTQ_HIGH_WATER_BYTES and
 * resume once it drains. */
typedef struct
{
    uint8_t *buf;
    size_t len; /* bytes stored in buf */
    size_t off; /* bytes already sent; pending = len - off */
    size_t cap;
} outq_t;

void outq_init(outq_t *q);
void outq_free(outq_t *q);
size_t outq_pending(const outq_t *q);

/* Append one framed message (header + fixed + data), network order done
 * for the header. Returns 0, or -1 on out-of-memory / length > MAX_PAYLOAD. */
int outq_push_msg(outq_t *q, uint16_t type, uint32_t req_id,
                  const void *fixed, uint32_t fixed_len,
                  const void *data, uint32_t data_len);

/* Write as much as the socket accepts without blocking (fd must be
 * O_NONBLOCK or you must have seen POLLOUT). Returns 0 when drained or
 * the socket would block, -1 on error / peer closed. */
int outq_flush(outq_t *q, int fd);

/* Names for logging (return "?" for unknown values)                   */
const char *job_state_str(job_state_t s);
const char *worker_state_str(worker_state_t s);
const char *msg_type_str(uint16_t type);
const char *err_str(err_code_t e);

/* Usernames are 1..MAX_USERNAME-1 chars of [A-Za-z0-9_.-]. Shared so the
 * client and the scheduler apply exactly the same rule. Returns 1 or 0. */
int username_valid(const char *name);
