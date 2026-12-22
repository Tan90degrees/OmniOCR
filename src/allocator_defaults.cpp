// Linked directly into each executable so the allocator sees these defaults
// before static initialization. MALLOC_CONF may override them at startup.
#ifdef OMNIOCR_JEMALLOC
#include <jemalloc/jemalloc.h>
extern "C" {
#ifdef OMNIOCR_PDF_WORKER
const char* malloc_conf = "narenas:2,max_background_threads:1,dirty_decay_ms:500,muzzy_decay_ms:0";
#else
const char* malloc_conf = "narenas:32,max_background_threads:4,dirty_decay_ms:2000,muzzy_decay_ms:1000";
#endif
}
#endif
