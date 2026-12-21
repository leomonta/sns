#pragma once

#include "errcode.h"
#include "types.h"

ERRFUNC NotFound404(const InboundHttpMessage *in, OutboundHttpMessage *out);

ERRFUNC BadRequest400(const InboundHttpMessage *in, OutboundHttpMessage *out);

ERRFUNC RequestTimeout408(const InboundHttpMessage *in, OutboundHttpMessage *out);
