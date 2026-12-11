#pragma once
/* Conservative VSH cover budget: JPEG plus its protocol NUL sentinel.
 * The image response header is built separately (130 B), so no second
 * full-size response buffer is needed. */
#define CDINFO_COVER_CAP (24 * 1024)
