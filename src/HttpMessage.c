#include "HttpMessage.h"

#include "MiniMap_StringRef_StringRef.h"
#include "StringRef.h"
#include "constants.h"
#include "utils.h"

#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <logger.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static void clean_parameter_map(MiniMap_StringRef_StringRef *map) {
	map->keys.count = 0;
	map->values.count = 0;
}

ERRFUNC create_InboundHttpMessage(StringOwn data, const TargetRegex *regexes, InboundHttpMessage *mex) {

	mex->raw_message_a = data;

	// body and header are divided by two newlines
	auto msg_separator = strnstr(mex->raw_message_a.str, "\r\n\r\n", data.len);

	if (msg_separator == NULL) {
		llog(LOG_ERROR, "Missing '\\r\\n\\r\\n' in between the message body and header\n");
		return PARSING_HEADER__MISSING_BLANK;
	}

	unsigned long header_len = (unsigned long)(msg_separator - data.str);

	StringRef header = (StringRef){data.str, header_len};
	mex->body        = (StringRef){data.str + header_len + 4, data.len - header_len - 4};

	// now i have the two stringRefs to the body and the header

	if (mex->parameters.keys.data == nullptr) {
		auto err = MiniMap_StringRef_StringRef_make(10, equal_StringRef, &mex->parameters);
		SNS_RET_IF_ERR(err)
	}

	// if the map is new this does nothing
	// if the map is old and full of references to now freed memory this avoids use after free
	// if the map is old and full of references to still valid memory this makes me do double work. But takes care of the case above
	clean_parameter_map(&mex->parameters);

	auto err = decompose_header(&header, regexes, mex);
	SNS_RET_IF_ERR(err)

	StringRef res = mex->header_options[RQ_CONTENT_LENGTH];
	if (res.len != 0) {
		long long content_len;
		auto      succ = string_to_num((StringView){res.str, res.len}, &content_len);
		if (!succ) {
			llog(LOG_ERROR, "[HEADER] Non numeric value in the Content-Length\n");
			return PARSING_HEADER__FAILED;
		}

		if ((size_t)(content_len) > mex->body.len) {
			// there may be data in the receive buffer
			return PARSING_HEADER__MISSING_DATA;
		}
		if ((size_t)(content_len) < mex->body.len) {
			// this is an error instead
			llog(LOG_ERROR, "[HEADER] Erroneous value in Content-Length (%lld) smaller than body size (%zu)\n", content_len, mex->body.len);
			return PARSING_HEADER__MALFORMED_REQUEST;
		}
	}

	err = decompose_message(mex);
	SNS_RET_IF_ERR(err)

	return NO_ERROR;
}

ERRFUNC destroy_InboundHttpMessage(InboundHttpMessage *mex) {

	if (mex->raw_message_a.str != nullptr) {
		free(mex->raw_message_a.str);
		mex->raw_message_a = (StringOwn){};
	}

	auto err = MiniMap_StringRef_StringRef_destroy(&mex->parameters);
	*mex     = (InboundHttpMessage){};

	return err;
}

ERRFUNC create_OutboundHttpMessage(OutboundHttpMessage *mex) {

	*mex = (OutboundHttpMessage){};

	return MiniMap_HTTPResponseOption_StringOwn_make(16, compare_HTTPResponseOption, &mex->header_options);
}

ERRFUNC destroy_OutboundHttpMessage(OutboundHttpMessage *mex) {

	for (size_t i = 0; i < mex->header_options.values.count; ++i) {
		free(mex->header_options.values.data[i].str);
	}

	auto err = MiniMap_HTTPResponseOption_StringOwn_destroy(&mex->header_options);
	SNS_RET_IF_ERR(err)
	free(mex->body.str);

	*mex = (OutboundHttpMessage){};

	return err;
}

ERRFUNC add_to_header_options(StringRef *key, StringRef *val, InboundHttpMessage *ctx) {

	StringView key_v = {key->str, key->len};
	auto       index = get_header_options_code(&key_v);
	StringRef  empty = {};
	if (val == nullptr) {
		// null value -> empty value
		val = &empty;
	}
	if (index >= RQ_ENUM_LEN) {
		llog(LOG_WARNING, "[HEADER] Could not recognize parameter '%.*s = %.*s'\n", clamp_to_positive_int(key->len), key->str, clamp_to_positive_int(val->len), val->str);
		return NO_ERROR; // it's fine for now
		                 // return PARSING_HEADER__UKNOWN_HEADER;
	}

	ctx->header_options[index] = *val;

	return NO_ERROR;
}

ERRFUNC add_to_params(StringRef *key, StringRef *val, InboundHttpMessage *ctx) {

	// I use this in different places throughout the body,
	// this means that I am actually modifying the body
	// this is fine since it should only be used internally.
	// If the necessity of keeping an intact copy of the body arises things will change
	StringView key_v = {key->str, key->len};
	auto       err   = url_decode(key, &key_v, true);
	SNS_RET_IF_ERR(err) // If I were to ignore the error (__MALFORMED_PERCENT_ENCODING) the user of the lib could see an incorrect value
	                    // and thus would need to check every single parameter
	                    // so we stop the parsing here

	StringRef empty = {};
	if (val == nullptr) {
		// null value -> empty value
		val = &empty;
	}
	StringView val_v = {val->str, val->len};
	err              = url_decode(val, &val_v, true);
	SNS_RET_IF_ERR(err)
	return MiniMap_StringRef_StringRef_set(&ctx->parameters, key, val); // if it return FAILED_ALLOCATION can't do much about it other than stopping parsing
}

static bool is_port_valid(StringRef port) {

	if (port.len > 5) {
		return false;
	}

	size_t portnum = 0;
	for (size_t i = 0; i < port.len; ++i) {
		auto chr = port.str[i];
		if (chr < '0' || chr > '9') {
			return false;
		}
		portnum = (portnum * 10) + (size_t)(chr - '0');
	}

	// can't be negative because '-' is caught in the loop
	// can't overflow because a size_t is bigger than 99999
	return portnum < 65536;
}

static bool is_ipv4_valid(StringRef host) {

	if (host.len < 7) {
		return false; // "0.0.0.0 is the shortest
	}

	char buff[INET_ADDRSTRLEN];

	if (host.len >= sizeof(buff)) {
		return false;
	}

	memcpy(buff, host.str, host.len);

	buff[host.len] = '\0'; // inet_pton wants a C string
	struct in_addr addr;
	// thank god `inet_pton` exixts.
	// We don't care about the actual conversion, only whether there are errors
	return inet_pton(AF_INET, buff, &addr) == 1;
}

static bool is_ipv6_valid(StringRef host) {

	if (host.len < 4 || host.str[host.len - 1] != ']') {
		return false; // "[::]" is the shortest
	}

	char   buff[INET6_ADDRSTRLEN];
	size_t n = host.len - 2;

	if (n >= sizeof(buff)) {
		return false;
	}

	memcpy(buff, host.str + 1, n);

	buff[n] = '\0'; // inet_pton wants a C string
	struct in6_addr addr;
	// 6thank god `inet_pton` exixts.
	// We don't care about the actual conversion, only whether there are errors
	return inet_pton(AF_INET6, buff, &addr) == 1;
}

static bool is_name_valid(StringRef host) {
	// RFC 1123: labels of letters, digits and '-', 1-63 characters, not starting or ending with '-',
	// 253 in all, separated by dots;
	size_t end = host.len;

	// traling dot is allowed
	if (end > 0 && host.str[end - 1] == '.') {
		--end;
	}

	if (end == 0 || end > 253) {
		return false;
	}

	size_t section_len = 0;
	for (size_t i = 0; i < end; ++i) {
		char chr = host.str[i];
		if (chr == '.') {
			// -. || ..
			// a section has to be at least a char wide and can't end with '-'
			if (section_len == 0 || host.str[i - 1] == '-') {
				return false;
			}
			section_len = 0;
			continue;
		}

		if (!isalnum(chr)) {
			// neither alpha nor a a dash, it's an illegal character
			if (chr != '-') {
				return false;
			}

			// only alphanumeric can be at the start (or end)
			if (section_len == 0) {
				return false;
			}
		}
		++section_len;
		if (section_len > 63) {
			return false;
		}
	}
	// last section has be > 0 && not end in '-'
	return section_len != 0 && host.str[end - 1] != '-';
}

static bool is_host_valid(StringRef host) {
	if (host.len == 0) {
		return false;
	}

	if (host.str[0] == '[') {
		return is_ipv6_valid(host);
	}

	// A last part made of digits only means an IPv4 address ("1.2.3.4", but also "1.2.3" or "999.1.1.1"):
	// it has to be a valid one, and an IPv4 address has no trailing dot. Everything else has to be a valid name.
	StringRef name = host;
	if (name.str[name.len - 1] == '.') {
		--name.len;
	}
	size_t last = name.len;
	while (last > 0 && name.str[last - 1] != '.') {
		--last;
	}

	bool numeric_last = last < name.len;
	for (size_t i = last; numeric_last && i < name.len; ++i) {
		numeric_last = name.str[i] >= '0' && name.str[i] <= '9';
	}

	if (numeric_last) {
		return name.len == host.len && is_ipv4_valid(host);
	}
	return is_name_valid(host);
}

static bool is_schema_valid(StringRef schema) {
	if (schema.len == 5 && strncasecmp(schema.str, "https", 5) == 0) {
		return true;
	}
	if (schema.len == 4 && strncasecmp(schema.str, "http", 4) == 0) {
		return true;
	}

	return false;
}

STATIC_ERRFUNC extract_url(const TargetRegex *regexes, StringRef target, StringRef *url, StringRef *host, StringRef *query) {

	regmatch_t matches[10] = {};

	matches[0] = (regmatch_t){
	    .rm_so = 0,
	    .rm_eo = clamp_to_positive_int(target.len), // technically truncating the legnth here but if someone is going to send me a request with a url 2^32 char long (4GiB) we have other problems
	};
	auto code = regexec(&regexes->full_regex, target.str, 10, matches, REG_STARTEND);

	if (code == REG_NOMATCH) {
		llog(LOG_ERROR, "[PARSING] Invalid target\n");
		return PARSING_HEADER__INVALID_URL;
	}

	StringRef schema   = {target.str + matches[2].rm_so, (size_t)(matches[2].rm_eo - matches[2].rm_so)};
	StringRef auth     = {target.str + matches[4].rm_so, (size_t)(matches[4].rm_eo - matches[4].rm_so)};
	StringRef r_url    = {target.str + matches[5].rm_so, (size_t)(matches[5].rm_eo - matches[5].rm_so)};
	StringRef r_query  = {target.str + matches[7].rm_so, (size_t)(matches[7].rm_eo - matches[7].rm_so)};
	StringRef fragment = {target.str + matches[8].rm_so, (size_t)(matches[8].rm_eo - matches[8].rm_so)};

	if (fragment.len != 0) {
		llog(LOG_ERROR, "[HEADER] Fragment specified in target (%.*s)\n", clamp_to_positive_int(target.len), target.str);
		return PARSING_HEADER__INVALID_URL;
	}

	if ((schema.len != 0 && auth.len == 0) || (schema.len == 0 && auth.len != 0)) {
		llog(LOG_ERROR, "[HEADER] Erroneous absolute form target (%.*s)\n", clamp_to_positive_int(target.len), target.str);
		return PARSING_HEADER__INVALID_URL;
	}

	if (!is_schema_valid(schema) && schema.len != 0) {
		llog(LOG_ERROR, "[HEADER] Invalid target's schema (%.*s)\n", clamp_to_positive_int(target.len), target.str);
		return PARSING_HEADER__INVALID_URL;
	}

	// normal url `/a/b/c?a=b&c=d`
	if (auth.len == 0) {
		// then the url has to exist
		if (r_url.len == 0) {
			llog(LOG_ERROR, "[HEADER] Url null (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}
		if (r_url.str[0] != '/') {
			llog(LOG_ERROR, "[HEADER] Url starts without '/' (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}
	} else {
		// absolute form url `https://host.com/a/b/c?a=b&c=d`
		if (r_query.len == 0 && r_url.len == 0) {
			// this target `https://host.com` is invalid
			llog(LOG_ERROR, "[HEADER] Url null (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}
		// whereas this one `https://host.com?a=b` is invalid
	}

	*url   = r_url;
	*query = r_query;

	if (auth.len > 0) {

		regmatch_t auth_matches[6] = {};

		auth_matches[0] = (regmatch_t){
		    .rm_so = 0,
		    .rm_eo = clamp_to_positive_int(auth.len), // technically truncating the legnth here but if someone is going to send me a request with a url 2^32 char long (4GiB) we have other problems
		};
		code = regexec(&regexes->auth_regex, auth.str, 6, auth_matches, REG_STARTEND);

		if (code == REG_NOMATCH) {
			llog(LOG_ERROR, "[PARSING] Invalid authority in the target\n");
			return PARSING_HEADER__INVALID_URL;
		}

		StringRef user   = {auth.str + auth_matches[2].rm_so, (size_t)(auth_matches[2].rm_eo - auth_matches[2].rm_so)};
		StringRef r_host = {auth.str + auth_matches[3].rm_so, (size_t)(auth_matches[3].rm_eo - auth_matches[3].rm_so)};
		StringRef port   = {auth.str + auth_matches[5].rm_so, (size_t)(auth_matches[5].rm_eo - auth_matches[5].rm_so)};

		if (user.len != 0) {
			llog(LOG_ERROR, "[HEADER] Userinfo not allowed in the request target (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}

		if (!is_port_valid(port)) {
			llog(LOG_ERROR, "[HEADER] Invalid target's port (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}

		if (!is_host_valid(r_host)) {
			llog(LOG_ERROR, "[HEADER] Invalid target's host (%.*s)\n", clamp_to_positive_int(target.len), target.str);
			return PARSING_HEADER__INVALID_URL;
		}

		*host = (StringRef){r_host.str, r_host.len};
	}

	return NO_ERROR;
}

ERRFUNC decompose_header(const StringRef *raw_header, const TargetRegex *regexes, InboundHttpMessage *mex) {

	// the first line should be "METHOD URL HTTP/Version"

	// this is the request line
	//  0 |1|    2   | [optional]
	// GET / HTTP/1.1\r\n

	const char *request_line_end = strnstr(raw_header->str, "\r\n", raw_header->len);
	size_t      request_line_len;
	if (request_line_end == nullptr) {
		// a request line without \r\n it's ok
		// but that means that the reuest line is the entire header
		request_line_len = raw_header->len;
		request_line_end = raw_header->str + raw_header->len;
	} else {
		request_line_len = (size_t)(request_line_end - raw_header->str);
	}

	StringRef request_line = {raw_header->str, request_line_len};

	const char *first_space = strnchr(request_line.str, ' ', request_line.len);
	if (first_space == nullptr) {
		llog(LOG_ERROR, "[HEADER] Missing space in the request line (%.*s)\n", clamp_to_positive_int(request_line.len), request_line.str);
		return PARSING_HEADER__MALFORMED_REQUEST_LINE;
	}

	const StringView after_first_space = {first_space + 1, request_line.len - (size_t)(first_space - request_line.str) - 1}; // move after the first space, and account for that in the length
	const char      *second_space      = strnchr(after_first_space.str, ' ', after_first_space.len);
	if (second_space == nullptr) {
		llog(LOG_ERROR, "[HEADER] Missing space in the request line (%.*s)\n", clamp_to_positive_int(request_line.len), request_line.str);
		return PARSING_HEADER__MALFORMED_REQUEST_LINE;
	}

	// the method start at the start of the header and is long the distance between the start and the first space
	StringView method_ref  = {request_line.str, (size_t)(first_space - request_line.str)};
	// the versiont start after the second space and is long the distance between the second and the end of the request lien
	StringView version_ref = {second_space + 1, (size_t)(request_line_end - second_space) - 1};

	// actually storing the values in the object
	mex->method = get_method_code(&method_ref);
	if (mex->method == HTTP_INVALID_METHOD) {
		llog(LOG_ERROR, "[HEADER] Invalid Http Method (%.*s)\n", clamp_to_positive_int(method_ref.len), method_ref.str);
		return PARSING_HEADER__MALFORMED_REQUEST_LINE;
	}

	mex->version = get_version_code(&version_ref);
	if (mex->version == HTTP_VER_UNKN) {
		llog(LOG_ERROR, "[HEADER] Invalid Http Version (%.*s)\n", clamp_to_positive_int(version_ref.len), version_ref.str);
		return PARSING_HEADER__MALFORMED_REQUEST_LINE;
	}
	// the url is 1 char after the method, and long the distance between the two spaces - 1
	auto target = (StringRef){request_line.str + method_ref.len + 1, (size_t)(second_space - first_space) - 1};

	// OPTIONS * case
	if (mex->method == HTTP_OPTIONS && target.len == 1 && target.str[0] == '*') {
		mex->url = target;
	} else {

		StringRef query = {};
		auto      err   = extract_url(regexes, target, &mex->url, &mex->host, &query);
		SNS_RET_IF_ERR(err)

		if (query.len != 0) {
			err = parse_options(&query, add_to_params, "&", '=', mex);
			SNS_RET_IF_ERR(err)
		}

		StringView url_v = {mex->url.str, mex->url.len};
		err              = url_decode(&mex->url, &url_v, false);
		SNS_RET_IF_ERR(err)
	}

	// if the header is comprised only of the request line I'm done here
	if (request_line_end == raw_header->str + raw_header->len) {
		return NO_ERROR;
	}

	auto      header_start   = (size_t)(request_line_end - raw_header->str);
	StringRef header_options = {raw_header->str + header_start + 2, raw_header->len - header_start - 2};

	return parse_options(&header_options, add_to_header_options, "\r\n", ':', mex);
}

ERRFUNC decompose_message(InboundHttpMessage *mex) {
	// if the client is sending some form data or other type od data we need to parse that

	auto content_type = mex->header_options[RQ_CONTENT_TYPE];

	StringView content_type_v = {content_type.str, content_type.len};

	// the content type indicates how parameters are showed
	if (strrefblank(&content_type)) {
		return NO_ERROR;
	}

	// type one, url encoded
	StringView form_urlencoded = TO_STRINGVIEW("application/x-www-form-urlencoded");
	StringView text_plain      = TO_STRINGVIEW("text/plain");
	if (equal_case_StringView(&form_urlencoded, &content_type_v)) {
		// the fields are separated from each others with a "&" and key -> value are separated with "="
		// plus they are encoded as a URL
		return parse_options(&mex->body, add_to_params, "&", '=', mex);

		// type two, plain text
	} else if (equal_case_StringView(&text_plain, &content_type_v)) {
		return parse_options(&mex->body, add_to_params, "\r\n", '=', mex);

		// type three, multipart form-data
	}
	// TODO: multipart form-data
	// } else if (strnstr(content_type.str, "multipart/form-data;", content_type.len) != nullptr) {
	// find the divisor
	//               0              |      1
	// multipart/form-data; boundary=----asdwadawd
	// auto eq = strnchr(content_type.str, '=', content_type.len);
	// sometimes the boundary is encolsed in quotes, take care of this case
	// if (eq == nullptr) {
	// 	llog(LOG_WARNING, "Malformed multipart form data, no '='\n");
	// 	return PARSING__MALFORMED_MULTIPART_FORMDATA;
	// }
	//
	// StringRef divisor = {eq, (size_t)(eq - content_type.str)};
	//
	// if (*eq == '"') {
	// 	++divisor.str;
	// 	--divisor.len;
	// }

	// http::parseFormData(body, divisor, parameters);
	// }

	return NO_ERROR;
}

ERRFUNC compose_message(const OutboundHttpMessage *msg, StringOwn *res) {

	// I preconstruct the status line so i don't have to do multiple allocations and string concatenations
	// The value to modify are at
	//                              11
	//                    012345678901
	char status_line[] = "HTTP/1.0 XXX ";
	auto phrase        = get_reason_phrase(msg->status_code);

	// A symbolic name for how long the status line is
	const size_t STATUS_LINE_LEN = sizeof(status_line) - 1;

	// the 2 is for the \r\n separator of the body
	// the other +2 if for the status line \r\n
	auto msg_len = STATUS_LINE_LEN + phrase.len + 2 + msg->header_len + 2 + msg->body.len;

	// the entire message length
	char *mem = malloc(msg_len);
	SNS_TEST_ALLOC(mem)
	memset(mem, '\0', msg_len);

	memcpy(mem, status_line, STATUS_LINE_LEN);
	memcpy(mem + STATUS_LINE_LEN, phrase.str, phrase.len);
	memcpy(mem + STATUS_LINE_LEN + phrase.len, "\r\n", 2);

	// set the status code digit by digit
	mem[11] = '0' + (char)((msg->status_code) % 10);
	mem[10] = '0' + (char)((msg->status_code / 10) % 10);
	mem[9]  = '0' + (char)((msg->status_code / 100) % 10);

	char *writer = mem + STATUS_LINE_LEN + phrase.len + 2;

	// add all headers
	for (size_t i = 0; i < msg->header_options.values.count; ++i) {

		HTTPResponseOption key = RP_ENUM_LEN;
		StringOwn          val = {};
		auto               err = MiniMap_HTTPResponseOption_StringOwn_get_by_index(&msg->header_options, i, &key, &val);
		SNS_RET_IF_ERR(err) // this can only return invalid index, which can't happen here because we are iterating them

		// the format is
		// name: value\r\n
		memcpy(writer, header_response_options_str[key].str, header_response_options_str[key].len);
		writer += header_response_options_str[key].len;

		memcpy(writer, ": ", 2);
		writer += 2;

		memcpy(writer, val.str, val.len);
		writer += val.len;

		memcpy(writer, "\r\n", 2);
		writer += 2;
	}

	// headr body separator
	memcpy(writer, "\r\n", 2);
	writer += 2;

	if (msg->body.len > 0) {
		memcpy(writer, msg->body.str, msg->body.len);
		writer += msg->body.len;
	}

	*res = (StringOwn){
	    .str = mem,
	    .len = msg_len,
	};

	return NO_ERROR;
}

HTTPMethod get_method_code(const StringView *request_method) {

	if (request_method->len == 0) {
		return HTTP_INVALID_METHOD;
	}

	// since the codes are sequential starting from 1
	// the 0 is for an invalid http method / verb
	for (HTTPMethod i = 1; i < HTTP_ENUM_LEN; ++i) {
		if (equal_StringView(request_method, &methods_str[i])) {
			return i;
		}
	}

	return HTTP_INVALID_METHOD;
}

HTTPVersion get_version_code(const StringView *http_version) {

	if (http_version->len == 0) {
		return HTTP_VER_UNKN;
	}

	for (HTTPVersion i = 1; i < HTTP_VER_ENUM_LEN; ++i) {
		if (equal_StringView(http_version, &versions_str[i])) {
			return i;
		}
	}

	return HTTP_VER_UNKN;
}

HTTPRequestOption get_header_options_code(const StringView *option) {

	for (HTTPRequestOption i = 0; i < RQ_ENUM_LEN; ++i) {
		if (equal_case_StringView(option, &header_request_options_str[i])) {
			return i;
		}
	}

	return RQ_ENUM_LEN;
}

ERRFUNC parse_options(const StringRef *segment, const OptionsProcessor fun, const char *chunk_sep, const char item_sep, InboundHttpMessage *ctx) {

	if (chunk_sep == nullptr) {
		llog(LOG_ERROR, "[PARSING] Refusing to parse chunks with a null chunk separator (%.*s)\n", clamp_to_positive_int(segment->len), segment->str);
		return PARSING__NULL_CHUNK_SEPARATOR;
	}

	StringRef   window        = {segment->str, segment->len};
	const char *segment_end   = segment->str + segment->len;
	auto        chunk_sep_len = strlen(chunk_sep);

	if (chunk_sep_len <= 0) {
		llog(LOG_ERROR, "[PARSING] Refusing to parse chunks with a null chunk separator (%.*s)\n", clamp_to_positive_int(segment->len), segment->str);
		return PARSING__NULL_CHUNK_SEPARATOR;
	}

	// ok as long as
	//  - the window start is inside the segment
	//  - the window end is inside the segment
	while (window.str < segment_end && (window.str + window.len <= segment_end)) {

		auto separator = strnstr(window.str, chunk_sep, window.len);

		// the chunk start is correct either way
		StringRef chunk = {window.str, window.len};

		// if the chunk separator was found that will dictate the length, else the chunk will be rest of the window (i.e. the rest of the data)
		if (separator != nullptr) {
			chunk.len = (size_t)(separator - window.str);
		}

		auto sep = strnchr(chunk.str, item_sep, chunk.len);
		if (sep == nullptr) {
			// I'll let the user decide what to do with value less keys (?debug&item=1&...
			if (!strrefblank(&chunk)) {
				auto err = fun(&chunk, nullptr, ctx);
				SNS_RET_IF_ERR(err)
			}
		} else {

			// everything is fine here
			size_t    pos = (size_t)(sep - chunk.str);                  // get the pointer difference from the start of the chunk and the position of the 'item_sep'
			StringRef key = {chunk.str, pos};                           // from the start of the chunk to before the 'item_sep'
			StringRef val = {chunk.str + pos + 1, chunk.len - pos - 1}; // from after the 'item_sep' to the end of the chunk

			key = trim_StringRef(&key);
			val = trim_StringRef(&val);

			// check if we actually have a key, the value can be empty
			if (!strrefblank(&key)) {
				auto err = fun(&key, &val, ctx);
				SNS_RET_IF_ERR(err)
			}
		}

		if (separator == nullptr) {
			break;
		}

		// start again at the end of the chunk
		window.str = chunk.str + chunk.len + chunk_sep_len; // this + `chunk_sep_len` skips the chunk so the next search does not find it again,
		                                                    // and also advances sligthly the window, pushing it out of segment and triggering the exit condition when there is no more data to parse
		window.len -= chunk.len + chunk_sep_len;
	}

	return NO_ERROR;
}

ERRFUNC add_header_option(const HTTPResponseOption option, const StringView value, OutboundHttpMessage *msg) {

	if (option >= RP_ENUM_LEN) {
		llog(LOG_ERROR, "[HEADER OPTION] Attempted to insert an unkonwn response option int the outbounf HTTP message %d\n", option);
		return INVALID_ARGUMENT;
	}

	auto opt_str = header_response_options_str[option];

	size_t len      = value.len;
	size_t calc_len = strnlen(value.str, value.len);
	if (calc_len < len) {
		len = calc_len;
	}

	char *new = strndup(value.str, len);
	SNS_TEST_ALLOC(new)

	StringOwn cpy = {new, len};

	// if something is already present at the requested position
	StringOwn old = {};
	auto      err = MiniMap_HTTPResponseOption_StringOwn_get(&msg->header_options, &option, &old);
	SNS_RET_IF_ERR(err) // this does not return an error yet

	auto set_err = MiniMap_HTTPResponseOption_StringOwn_set(&msg->header_options, &option, &cpy);
	if (set_err > NO_OP) {
		free(new);
		return set_err;
	} // cpy is not nullptr, so here we can only get FAILED_ALLOCATION

	// if we are here we both have set the new option and have a copy of the old one
	// I set the new one before completely destroying the old one to be sure that the operation is 'atomic'
	// if `get` fails ok, no data written. If `set` fails ok, still no data was written
	// but if I free the old after the `get` but before the `set` the `set` might fail the fuction would return without
	// having inserted the new valued but having delete, and lost, the old value

	// something was present, need to unreserve the space it reserved
	if (err == NO_ERROR) {
		//                 name     ': ' value '\r\n'
		msg->header_len -= (opt_str.len + 2 + old.len + 2);

		// free it if it was something
		if (old.str != nullptr) {
			// free it
			free(old.str);
		}
	}

	// account the bytes that will be added later
	//                 name     ': ' value '\r\n'
	msg->header_len += (opt_str.len + 2 + cpy.len + 2);

	return NO_ERROR;
}

/**
 * Parse the data divided by special divisor in form data and then insert them in the parameters map in the httpMessage
 *
 * @param params the parameters encodedn in form data
 * @param divisor the unique divisor string used in the data
 * @param parameters the map where to put the parameters found
 */
// void http::parseFormData(const std::string &params, std::string &divisor, std::unordered_map<std::string, std::string> &parameters) {
//
//     PROFILE_FUNCTION();
//
//     std::vector<std::string> temp;
//
//     auto datas = split(params, divisor);
//
//     // the last place always contains "--", no real data in here
//     datas.pop_back();
//     datas.erase(datas.begin());
//
//     for (size_t i = 0; i < datas.size(); i++) {
//         // 0 |||||                    1                        ||||||2|||||  3   | 4  |
//         //   \r\n|Content-Disposition: form-data; name="field1"|\r\n| \r\n|value1|\r\n|
//         //                            0                                      1
//         std::vector<std::string> option_value = split(datas[i], "\r\n");
//         option_value.pop_back();                      // pos 4
//         option_value.erase(option_value.begin() + 2); // pos 2
//         option_value.erase(option_value.begin());     // pos 0
//
//         //                0              ||      1      ||         2
//         // Content-Disposition: form-data; name="field1"; filename="example.txt"
//         std::vector<std::string> options = split(option_value[0], "; ");
//
//         // jump directly to "name="
//         std::string name = options[1].substr(5);
//         // remove heading and trailing double quotes "
//         name.pop_back();
//         name.erase(name.begin());
//
//         parameters[name] = option_value[1];
//     }
// }
