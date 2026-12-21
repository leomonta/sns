#include "utils.h"

#include "logger.h"

#include <assert.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define ZLIB_CONST
#include <zlib.h>

// these are thread local to prevent an allocation, if the values need to persist past a print, or similar, they need to be stored somewhere else
static thread_local char buffer[80];
static thread_local char digits_str_buffer[41]; // enough to represent 2^128, null terminator and then some

StringView getUTC() {

	// Get the date in UTC/GMT
	time_t    unixtime;
	struct tm UTC;

	// set unix time on unixtime
	time(&unixtime);
	gmtime_r(&unixtime, &UTC);

	// format based on rfc822 revision rfc1123
	auto len = strftime(buffer, 80, "%a, %d %b %Y %H:%M:%S GMT", &UTC);

	return (StringView){buffer, len};
}

long long get_timespec_diff_ms(const struct timespec *begin, const struct timespec *end) {

	auto diff_sec = end->tv_sec - begin->tv_sec;
	auto diff_nsec = end->tv_nsec - begin->tv_nsec;

	long long m_sec = (long long)(diff_sec) * 1'000;
	long long m_nsec = (long long)(diff_nsec) / 1'000'000;
	return m_sec + m_nsec;
}

ERRFUNC url_decode(StringRef *dst, const StringView *src, bool do_plus) {

	char a, b;

	size_t write_index = 0;
	size_t read_index  = 0;

	while (read_index < src->len && write_index < dst->len) {

		// html whatever thingy to decode
		if (src->str[read_index] == '%') {
			// I have to dereference here instead of using a variable because before the if I don't know if I might be dereferencing outside of the buffer
			if (read_index + 2 >= src->len || (!isxdigit((unsigned char)src->str[read_index + 1]) || !isxdigit((unsigned char)src->str[read_index + 2]))) {
				// specifying a percent encoding without the two x digits is malformed
				llog(LOG_ERROR, "[PARSING] Incomplete or invalid percent encoding (%.*s)\n", clamp_to_positive_int(src->len - read_index), src->str + read_index);
				return PARSING_HEADER__MALFORMED_PERCENT_ENCODING;
			}
			a = src->str[read_index + 1];
			b = src->str[read_index + 2];

			if (a >= 'a') {
				a -= 'a' - 'A';
			}
			if (a >= 'A') {
				a -= ('A' - 10);
			} else {
				a -= '0';
			}
			if (b >= 'a') {
				b -= 'a' - 'A';
			}
			if (b >= 'A') {
				b -= ('A' - 10);
			} else {
				b -= '0';
			}
			dst->str[write_index] = (char)(16 * a) + b;
			write_index++;
			read_index += 3;
		} else if (do_plus && src->str[read_index] == '+') {
			dst->str[write_index] = ' ';
			write_index++;
			read_index++;
		} else {
			dst->str[write_index] = src->str[read_index];
			write_index++;
			read_index++;
		}
	}

	dst->len = write_index;

	return NO_ERROR;
}

ERRFUNC compress_gz(const StringView *data, StringOwn *output) {

	*output = (StringOwn){};

	if (data->len > UINT_MAX) {
		llog(LOG_ERROR, "[COMPRESS] Attempting to compress more than 2^32 B (%zu B) of data\n", data->len);
		return INVALID_ARGUMENT;
	}

	output->len = 1024 + data->len / 5; // random ~ ish estimate for compression ratio on text files
	output->str = malloc(output->len);
	if (output->str == NULL) {
		llog(LOG_FATAL, "[ALLOCATION] Allocation returned NULL: %d, %s\n", errno, strerror(errno));
		*output = (StringOwn){};
		return FAILED_ALLOCATION;
	}

	z_stream deflate_s;
	deflate_s.zalloc    = Z_NULL;
	deflate_s.zfree     = Z_NULL;
	deflate_s.opaque    = Z_NULL;
	deflate_s.avail_in  = 0;
	deflate_s.next_in   = Z_NULL;
	deflate_s.avail_out = (unsigned int)output->len;
	deflate_s.next_out  = (Bytef *)output->str;

	constexpr int window_bits = 15 + 16; // gzip with windowbits of 15

	constexpr int mem_level = 8;

	if (deflateInit2(&deflate_s, Z_BEST_COMPRESSION, Z_DEFLATED, window_bits, mem_level, Z_DEFAULT_STRATEGY) != Z_OK) {
		llog(LOG_ERROR, "[COMPRESS] Deflate init failed\n");
		free(output->str);
		*output = (StringOwn){};
		return ZLIB__INIT_FAILED;
	}

	deflate_s.next_in  = (const Bytef *)data->str;
	deflate_s.avail_in = (uInt)data->len;

	ErrCode err = NO_ERROR;

	while (true) {
		auto zerr = deflate(&deflate_s, Z_FINISH);
		if (zerr == Z_STREAM_ERROR) {
			llog(LOG_ERROR, "[COMPRESS] Something fundamental went wrong or there is a bug\n");
			free(output->str);
			*output = (StringOwn){};

			err = ZLIB__COMPRESS_FAILED;
			goto cleanup;
		}

		if (zerr == Z_STREAM_END || deflate_s.avail_out != 0) { // Since I'm using `Z_FINISH` for the flushing in `deflate`, `Z_STREAM_END` means that we are done
			break;
		}

		// deflate needs more data
		auto n_len = (output->len / 2) * 3 + 1024;
		auto n_str = realloc(output->str, n_len);
		if (n_str == NULL) {
			llog(LOG_FATAL, "[ALLOCATION] Allocation returned NULL: %d, %s\n", errno, strerror(errno));
			free(output->str);
			*output = (StringOwn){};

			err = FAILED_ALLOCATION;
			goto cleanup;
		}
		output->str = n_str;
		output->len = n_len;

		deflate_s.avail_out = (unsigned int)(output->len - deflate_s.total_out);
		deflate_s.next_out  = (Bytef *)(output->str + deflate_s.total_out);
	}
	output->len = deflate_s.total_out;

cleanup:
	auto zerr = deflateEnd(&deflate_s);
	// Z_DATA_ERROR may happen when realloc failed and we are trying to close the z stream prematurely
	// regardless deflate cleans up after itself so this is fine,
	if (zerr == Z_STREAM_ERROR) {
		llog(LOG_ERROR, "[COMPRESS] Something fundamental went wrong or there is a bug (%s)\n", deflate_s.msg == NULL ? "" : deflate_s.msg);
		// might have arrived here from a failed allocation, in that case the pointer has already been freed
		if (output->str != nullptr) {
			free(output->str);
		}
		*output = (StringOwn){};
		return ZLIB__COMPRESS_FAILED;
	}

	return err;
}

void trimwhitespace(char *str) {

	char *nEnd;
	char *nStart = str;

	// Trim leading space
	while (isspace((unsigned char)*nStart)) {
		nStart++;
	}

	// All spaces?
	if (*nStart == 0) {
		str[0] = '\0';
		return;
	}

	// Trim trailing space
	nEnd = nStart + strlen(nStart) - 1;
	while (nEnd > nStart && isspace((unsigned char)*nEnd)) {
		nEnd--;
	}

	// Write new null terminator character
	nEnd[1] = '\0';

	auto size = strlen(nStart);

	memmove(str, nStart, size + 1); // there has to be a null terminator, so this is fine
}

#if !defined(__FreeBSD__) // bsd has strnstr in string.h

const char *strnstr(const char *haystack, const char *needle, const size_t count) {

	if (count == 0) {
		return nullptr;
	}

	if (needle == nullptr) {
		return haystack;
	}

	size_t Itr = 0;

	for (size_t i = 0; i < count && haystack[i] != '\0'; ++i) {

		if (haystack[i] == needle[Itr]) {
			++Itr;
			if (needle[Itr] == '\0') {
				// match
				return haystack + i - Itr + 1;
			}

		} else {
			// reset back the search
			i -= Itr;
			Itr = 0;
		}
	}

	// no match
	return nullptr;
}

#endif

const char *strnchr(const char *str, int chr, const size_t count) {

	for (size_t i = 0; i < count; ++i) {
		if (*str == chr) {
			return str;
		}

		++str;
	}

	return nullptr;
}

const char *strrnchr(const char *str, int chr, const size_t count) {

	for (size_t i = count - 1; i < count; --i) {
		if (str[i] == chr) {
			return str + i;
		}
	}

	return nullptr;
}

StringRef trim_StringRef(StringRef *str_ref) {
	size_t newStart;

	for (newStart = 0; newStart < str_ref->len; ++newStart) {
		if (!isspace((unsigned char)str_ref->str[newStart])) {
			break;
		}
	}

	StringRef res = {
	    str_ref->str + newStart,
	    str_ref->len - newStart};

	size_t newEnd;
	for (newEnd = 0; newEnd < res.len; ++newEnd) {
		if (!isspace((unsigned char)res.str[res.len - newEnd - 1])) {
			break;
		}
	}
	res.len -= newEnd;

	return res;
}

bool strrefblank(const StringRef *str_ref) {

	if (str_ref->len == 0) {
		return true;
	}

	for (size_t i = 0; i < str_ref->len; ++i) {
		// isspace checks for
		// space, horizontal tab, and whitespaces (\n \r \v \f)
		if (!isspace((unsigned char)str_ref->str[i])) {
			return false;
		}
	}

	return true;
}

// https://stackoverflow.com/questions/1068849/how-do-i-determine-the-number-of-digits-of-an-integer-in-c
static unsigned char get_num_digits(size_t n) {
	unsigned char r = 1;

	if (n >= 10000000000000000) {
		r += 16;
		n /= 10000000000000000;
	}
	if (n >= 100000000) {
		r += 8;
		n /= 100000000;
	}
	if (n >= 10000) {
		r += 4;
		n /= 10000;
	}
	if (n >= 100) {
		r += 2;
		n /= 100;
	}
	if (n >= 10) {
		r++;
	}

	return r;
}

StringRef num_to_string(size_t number) {

	unsigned digits = get_num_digits(number);

	char *str = digits_str_buffer;

	// < digits cause (unsigned 0 - 1 = UINT_MAX)
	for (size_t i = (digits - 1); i < digits; --i) {
		str[i] = (char)(number % 10) + '0';
		number = number / 10;
	}
	str[digits] = '\0';

	return (StringRef){str, digits};
}

bool string_to_num(StringView repr, long long *number) {

	*number = 0;

	if (repr.len == 0) {
		return false;
	}

	bool decoding = false;
	bool negate   = false;
	for (size_t i = 0; i < repr.len; ++i) {
		auto chr = repr.str[i];
		if (!decoding) {
			if (chr == '-') {
				if (i + 1 < repr.len && isdigit(repr.str[i + 1])) {
					negate   = true;
					decoding = true;
				}
				continue;
			}
			if (isdigit(chr)) {
				decoding = true;
			}
		}
		if (decoding) {
			if (!isdigit(chr)) {
				break;
			} else {
				auto digit = (chr - '0');
				// Am I below the number that, calculated, would reach the absolute smallest value possible?
				if (((LLONG_MIN + digit) / 10) > *number) {
					// then return false
					return false;
				} else {
					// I have to subtract here because there i one more negative number than positive
					*number = (*number * 10) - digit;
				}
			}
		}
	}

	if (!negate) {
		if (*number == LLONG_MIN) {
			return false;
		}
		*number *= -1;
	}

	return decoding;
}

bool compare_HTTPResponseOption(const HTTPResponseOption *lhs, const HTTPResponseOption *rhs) {
	return *lhs == *rhs;
}

StringView get_reason_phrase(unsigned short statusCode) {

	switch (statusCode) {
	case 100:
		return TO_STRINGVIEW("Continue");
	case 101:
		return TO_STRINGVIEW("Switching Protocols");
	case 200:
		return TO_STRINGVIEW("OK");
	case 201:
		return TO_STRINGVIEW("Created");
	case 202:
		return TO_STRINGVIEW("Accepted");
	case 203:
		return TO_STRINGVIEW("Non-Authoritative Information");
	case 204:
		return TO_STRINGVIEW("No Content");
	case 205:
		return TO_STRINGVIEW("Reset Content");
	case 206:
		return TO_STRINGVIEW("Partial Content");
	case 300:
		return TO_STRINGVIEW("Multiple Choices");
	case 301:
		return TO_STRINGVIEW("Moved Permanently");
	case 302:
		return TO_STRINGVIEW("Found");
	case 303:
		return TO_STRINGVIEW("See Other");
	case 304:
		return TO_STRINGVIEW("Not Modified");
	case 305:
		return TO_STRINGVIEW("Use Proxy");
	case 307:
		return TO_STRINGVIEW("Temporary Redirect");
	case 400:
		return TO_STRINGVIEW("Bad Request");
	case 401:
		return TO_STRINGVIEW("Unauthorized");
	case 402:
		return TO_STRINGVIEW("Payment Required");
	case 403:
		return TO_STRINGVIEW("Forbidden");
	case 404:
		return TO_STRINGVIEW("Not Found");
	case 405:
		return TO_STRINGVIEW("Method Not Allowed");
	case 406:
		return TO_STRINGVIEW("Not Acceptable");
	case 407:
		return TO_STRINGVIEW("Proxy Authentication Required");
	case 408:
		return TO_STRINGVIEW("Request Time-out");
	case 409:
		return TO_STRINGVIEW("Conflict");
	case 410:
		return TO_STRINGVIEW("Gone");
	case 411:
		return TO_STRINGVIEW("Length Required");
	case 412:
		return TO_STRINGVIEW("Precondition Failed");
	case 413:
		return TO_STRINGVIEW("Request Entity Too Large");
	case 414:
		return TO_STRINGVIEW("Request-URI Too Large");
	case 415:
		return TO_STRINGVIEW("Unsupported Media Type");
	case 416:
		return TO_STRINGVIEW("Requested range not satisfiable");
	case 417:
		return TO_STRINGVIEW("Expectation Failed");
	case 500:
		return TO_STRINGVIEW("Internal Server Error");
	case 501:
		return TO_STRINGVIEW("Not Implemented");
	case 502:
		return TO_STRINGVIEW("Bad Gateway");
	case 503:
		return TO_STRINGVIEW("Service Unavailable");
	case 504:
		return TO_STRINGVIEW("Gateway Time-out");
	case 505:
		return TO_STRINGVIEW("HTTP Version not supported");
	default:
		return TO_STRINGVIEW("UNKN");
	}
}
