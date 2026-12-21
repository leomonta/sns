#pragma once

#include "MiniMap_HTTPResponseOption_StringOwn.h"
#include "MiniMap_StringRef_StringRef.h"
#include "MiniVector_MessageProcessor.h"
#include "MiniVector_StringView.h"
#include "MiniVector_regex_t.h"
#include "RingBuffer_ResolverData.h"
#include "StringRef.h"
#include "constants.h"
#include "tcpConn.h"
#include "types_fwd.h"

#include <openssl/crypto.h>
#include <regex.h>
#include <semaphore.h>

/*
 * I use two representation of an http message for 2 reasons,
 * 1. the inbound include the entire raw message allocated, message used by every stringRef in the struct,
 * the outbound message does not contain the raw message, the parameters (form or query), the requested url and the request method,
 * but makes use of a numeric status code, these differences make the outbound one much smaller
 *
 * 2. the inbound can make use of a lot of const strings, the outbound cannot
 */

struct InboundHttpMessage {
	StringOwn                   raw_message_a;               // the StringOwn containing the entire header, the _a means it's heap allocated. It might contain decoding artefacts since url decoding happends in place
	MiniMap_StringRef_StringRef parameters;                  // contain the data sent in the forms and query parameters
	StringRef                   header_options[RQ_ENUM_LEN]; // an 'hash map' where to store the decoded header options
	StringRef                   url;                         // the resource asked from the client, it may have `len == 0` if the request received from the client was in absolute form
	StringRef                   body;                        // the content of the message, what the message is about. It might contain decoding artefacts since url decoding happends in place
	StringRef                   host;                        // the host of the autority part of the target, if present, else empty
	HTTPMethod                  method;                      // the appropriate http method, GET, POST, PATCH
	HTTPVersion                 version;                     // the version of the http header (1.0, 1.1, 2.0, ...)
};

struct OutboundHttpMessage {
	MiniMap_HTTPResponseOption_StringOwn header_options; // represent the header as the collection of the single options -> value
	size_t                               header_len;     // how many bytes are there in the header
	StringOwn                            body;           // the content of the message, what the message is about
	uint16_t                             status_code;    // 200, 404, 500, etc etc
	HTTPVersion                          version;        // the version of the http header (1.0, 1.1, 2.0, ...)
};

typedef ErrCode (*OptionsProcessor)(StringRef *a, StringRef *b, InboundHttpMessage *ctx);

typedef struct {
	regex_t full_regex;
	regex_t auth_regex;
} TargetRegex;

typedef struct {
	// I need to store the message processors and the paths associated,
	// but also the compiled regex if they are regex route
	// but since I can't compare `regex_t` I also need to store the original string that it's based on (this is needed for deletion)
	// so I store all three and they are connected by the index. i.e. route at index 5 is (potentially) compiled to the regex at index 5 and the processors that should be used for it is at index 5
	MiniVector_StringView       names;
	MiniVector_regex_t          regexes;
	MiniVector_MessageProcessor processors;
	MessageProcessor            default_processor; // the message processor to use if none of other matches
	TargetRegex                 target_regexes;
} SNSRoutes;

typedef struct {
	StringRef      base_dir;
	unsigned short tcp_port;
} SNSSettings;

struct ResolverData {
	SSL             *ssl;
	const Socket     client_socket;
	const SNSRoutes *routes_info;
};

typedef struct {
	RingBuffer_ResolverData ring_buffer;  // the jobs arranged in a threadBuffer
	sem_t                   sempahore;    // semaphore to decide how many can get in the critical section
	pthread_mutex_t         mutex;        // mutex to enter the critical section
	size_t                  thread_count; // num of threads allocated in *threads
	pthread_t              *threads;      // array of the pthreads started, it will not change once the tpoll is created
	bool                    stop;         // should the threads stop
} ThreadPool;

typedef struct {
	SSL_CTX   *ssl_context;
	ThreadPool thread_pool;
	pthread_t  request_acceptor;
	time_t     start_time;
	Socket     server_socket;
} ServerInfo;

typedef struct {
	SNSRoutes   routes;
	SNSSettings settings;
	ServerInfo  info;
} SNSServer;
