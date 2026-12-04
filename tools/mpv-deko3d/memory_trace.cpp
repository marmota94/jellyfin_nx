// SPDX-License-Identifier: GPL-3.0-or-later
// Probe-only allocation ownership tracing. Fixed storage avoids tracing itself.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
namespace {
struct Entry {void* pointer;size_t size;uintptr_t caller;};
constexpr size_t Capacity=131072;
Entry entries[Capacity];
std::atomic_flag locked=ATOMIC_FLAG_INIT;
unsigned overflow;
struct Lock {Lock(){while(locked.test_and_set(std::memory_order_acquire)) {}}
    ~Lock(){locked.clear(std::memory_order_release);}};
void erase(void* pointer) {
    if(!pointer) return;
    size_t at=(reinterpret_cast<uintptr_t>(pointer)>>4)%Capacity;
    for(size_t n=0;n<Capacity;++n,at=(at+1)%Capacity) {
        if(!entries[at].pointer) return;
        if(entries[at].pointer==pointer) {entries[at].pointer=reinterpret_cast<void*>(1);return;}
    }
}
void put(void* pointer,size_t size,uintptr_t caller) {
    if(!pointer) return;
    size_t at=(reinterpret_cast<uintptr_t>(pointer)>>4)%Capacity,empty=Capacity;
    for(size_t n=0;n<Capacity;++n,at=(at+1)%Capacity) {
        if(entries[at].pointer==reinterpret_cast<void*>(1) && empty==Capacity) empty=at;
        if(entries[at].pointer==pointer) {entries[at]={pointer,size,caller};return;}
        if(!entries[at].pointer) {
            if(empty!=Capacity) at=empty;
            entries[at]={pointer,size,caller};return;
        }
    }
    if(empty!=Capacity) entries[empty]={pointer,size,caller}; else ++overflow;
}
struct Site {uintptr_t caller;long long bytes,count;};
Site baseline[2048],current[2048];
size_t summarize(Site* sites) {
    for(size_t i=0;i<2048;++i) sites[i]={};
    size_t used=0;
    for(const auto& e:entries) if(reinterpret_cast<uintptr_t>(e.pointer)>1) {
        size_t i=0;while(i<used && sites[i].caller!=e.caller) ++i;
        if(i==used) {if(used==2048) {++overflow;continue;} sites[used++].caller=e.caller;}
        sites[i].bytes+=e.size;++sites[i].count;
    }
    return used;
}
size_t baselineCount;
}
extern "C" {
void* __real_malloc(size_t);
void* __real_calloc(size_t,size_t);
void* __real_realloc(void*,size_t);
void* __real_memalign(size_t,size_t);
int __real_posix_memalign(void**,size_t,size_t);
void __real_free(void*);
void* __wrap_malloc(size_t size) {
    void* p=__real_malloc(size);Lock lock;put(p,size,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));return p;
}
void* __wrap_calloc(size_t n,size_t size) {
    void* p=__real_calloc(n,size);Lock lock;put(p,n*size,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));return p;
}
void* __wrap_memalign(size_t align,size_t size) {
    void* p=__real_memalign(align,size);Lock lock;put(p,size,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));return p;
}
int __wrap_posix_memalign(void** p,size_t align,size_t size) {
    int result=__real_posix_memalign(p,align,size);
    if(!result) {Lock lock;put(*p,size,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));}return result;
}
void* __wrap_realloc(void* old,size_t size) {
    // Serialize bookkeeping with free: old may be recycled by another thread
    // as soon as the allocator returns a moved block.
    Lock lock;void* p=__real_realloc(old,size);
    if(p || !size) {erase(old);put(p,size,reinterpret_cast<uintptr_t>(__builtin_return_address(0)));}return p;
}
void __wrap_free(void* p) { {Lock lock;erase(p);} __real_free(p); }
void jf_memory_trace_baseline() {Lock lock;baselineCount=summarize(baseline);}
void jf_memory_trace_report(FILE* output) {
    size_t count;unsigned lost;
    {Lock lock;count=summarize(current);lost=overflow;}
    std::fprintf(output,"JF_TRACE {\"event\":\"trace_anchor\",\"address\":%llu,\"overflow\":%u}\n",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&jf_memory_trace_report)),lost);
    for(size_t i=0;i<count;++i) {
        auto& s=current[i];long long bytes=s.bytes,blocks=s.count;
        for(size_t j=0;j<baselineCount;++j) if(baseline[j].caller==s.caller) {
            bytes-=baseline[j].bytes;blocks-=baseline[j].count;break;
        }
        if(bytes>1024) std::fprintf(output,
            "JF_TRACE {\"event\":\"retained_site\",\"caller\":%llu,\"bytes\":%lld,\"blocks\":%lld}\n",
            static_cast<unsigned long long>(s.caller),bytes,blocks);
    }
    std::fflush(output);
}
}
