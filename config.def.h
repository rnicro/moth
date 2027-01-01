/* See LICENSE file for copyright and license details. */
/* Default settings; can be overriden by command line. */

static const char *fonts[]  = { "monospace:size=10" }; /* -f option overrides fonts[0] */
static const char *prompt   = NULL;                    /* -p option; prompt to the left of input field */
static uint32_t colors[][2] = {
	/*               fg         bg          */
	[SchemeNorm] = { 0xbbbbbbff, 0x222222ff },
	[SchemeSel]  = { 0xeeeeeeff, 0x005577ff },
};

/* -o option; if provided, use that output instead of default output */
static const char *output_name = NULL;

/*
 * Characters separating words for word-boundary navigation
 * for example: " /?\"&[]"
 */
static const char worddelimiters[] = " ";
