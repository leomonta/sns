#pragma once
#include "errcode.h"

typedef struct InboundHttpMessage  InboundHttpMessage;
typedef struct OutboundHttpMessage OutboundHttpMessage;
typedef struct ResolverData        ResolverData;

/**
 * \fn ErrCode MessageProcessor(const InboundHttpMessage *in_message, OutboundHttpMessage *out_message)
 * User define function that fill in the desired data into the `out_message` and sents the appropriate headers
 *
 * The user should set the headers, the body content and the status code to complete the request. Regardless, a no-op would result in a valid response with status code 204
 * THE HEADERS SHOULD NOT BE ADDED DIRECTLY TO THE UNDERLYING STRUCTURE BUT THE APPROPRIATE METHOD `add_header_option` SHOULD BE USED
 *
 * \param[in] in_message the message received from the client and routed to this `MessageProcessor`.
 *   It is always properly constructed and __should not__ be destroyed.
 * \param[out] out_message the message to send to the client.
 *   It is always properly constructed and __should not__ be destroyed.
 *   It has the following defaults: Status code: 204, Http Version: HTTPT/1.1, Content-length: 0, Server: <Current server version>, Date: <approximate date before the call to this MessageProcessor>
 *
 * \return an error code describing if and which error occurred
 *  - Any ErrCode other than `NO_OP` or `NO_ERROR` will cause the server to ingore the content of the `out_message` and respond with a <500 Internal Server Error> to the client
 */
typedef ErrCode (*MessageProcessor)(const InboundHttpMessage *in_message, OutboundHttpMessage *out_message);
