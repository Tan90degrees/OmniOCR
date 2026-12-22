#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <unistd.h>
#ifdef OMNIOCR_JEMALLOC
#include <jemalloc/jemalloc.h>
#endif

namespace omniocr::heap {
struct Stats {
    uint64_t allocated=0, active=0, resident=0, mapped=0, retained=0, dirty=0, muzzy=0;
    uint64_t purges=0, errors=0;
    int64_t dirty_ms=0, muzzy_ms=0;
    unsigned arenas=0;
    bool available=false, background=false;
};
#ifdef OMNIOCR_JEMALLOC
inline constexpr const char* name="jemalloc";
inline uint64_t purges=0, errors=0; // one writer per process
template<class T> bool read(const std::string& key,T& value) {
    size_t n=sizeof(value);
    return mallctl(key.c_str(),&value,&n,nullptr,0)==0;
}
template<class T> void set(const std::string& key,T value) {
    if (mallctl(key.c_str(),nullptr,nullptr,&value,sizeof(value))) ++errors;
}
inline void initialize() { set("background_thread",true); }
inline const auto all=std::to_string(MALLCTL_ARENAS_ALL);
inline void purge() {
    if (mallctl(("arena."+all+".purge").c_str(),nullptr,nullptr,nullptr,0)) ++errors;
    else ++purges;
}
inline void decay(ssize_t dirty,ssize_t muzzy) {
    set("arenas.dirty_decay_ms",dirty);
    set("arenas.muzzy_decay_ms",muzzy);
    unsigned count=0;
    if (!read("arenas.narenas",count)) { ++errors; return; }
    for (unsigned i=0;i<count;++i) {
        const auto prefix="arena."+std::to_string(i)+".";
        bool initialized=false;
        if (!read(prefix+"initialized",initialized) || !initialized) continue;
        set(prefix+"dirty_decay_ms",dirty);
        set(prefix+"muzzy_decay_ms",muzzy);
    }
}
inline Stats snapshot() {
    Stats s;
    uint64_t epoch=1;
    set("epoch",epoch);
    read("background_thread",s.background);
    read("opt.narenas",s.arenas);
    read("arenas.dirty_decay_ms",s.dirty_ms);
    read("arenas.muzzy_decay_ms",s.muzzy_ms);
    size_t page=0,dirty=0,muzzy=0;
    const auto prefix="stats.arenas."+all+".";
    s.available=read("stats.allocated",s.allocated) && read("stats.active",s.active) &&
        read("stats.resident",s.resident) && read("stats.mapped",s.mapped) &&
        read("stats.retained",s.retained) && read("arenas.page",page) &&
        read(prefix+"pdirty",dirty) && read(prefix+"pmuzzy",muzzy);
    s.dirty=dirty*page;
    s.muzzy=muzzy*page;
    s.purges=purges;
    s.errors=errors;
    return s;
}
#else
inline constexpr const char* name="system";
inline void initialize() {}
inline void purge() {}
inline void decay(ssize_t,ssize_t) {}
inline Stats snapshot() { return {}; }
#endif
}
