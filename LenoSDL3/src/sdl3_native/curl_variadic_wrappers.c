/* Fixed-signature wrappers for Darwin ARM64 variadic libcurl calls.
   Build into sdl3_native.dylib on macOS; other platforms do not use this file. */
#include <dlfcn.h>
#include <stddef.h>
#include <stdlib.h>

static void* l3_open_curl_wrap(void){
    static void* cached=0;
    if(cached) return cached;
    const char* env=getenv("LENO_CURL_LIB");
    void* h=0;
    if(env && *env) h=dlopen(env,RTLD_NOW);
    if(!h) h=dlopen("@loader_path/libcurl.dylib",RTLD_NOW);
    if(!h) h=dlopen("@loader_path/../../../LenoWeb/lib/mac/libcurl.dylib",RTLD_NOW);
    if(!h) h=dlopen("@rpath/libcurl.dylib",RTLD_NOW);
    if(!h) h=dlopen("libcurl.dylib",RTLD_NOW);
    if(!h) h=dlopen("/usr/lib/libcurl.4.dylib",RTLD_NOW);
    if(h) cached=h;
    return h;
}

typedef int (*l3_setopt_fn)(void*, int, ...);
static l3_setopt_fn l3_setopt(void){
    static l3_setopt_fn fn=0;
    if(!fn){ void* h=l3_open_curl_wrap(); if(h) fn=(l3_setopt_fn)dlsym(h,"curl_easy_setopt"); }
    return fn;
}
int l3_curl_setopt_long(void* h,int o,long v){ l3_setopt_fn f=l3_setopt(); return f?f(h,o,v):-1; }
int l3_curl_setopt_str(void* h,int o,const char* v){ l3_setopt_fn f=l3_setopt(); return f?f(h,o,v):-1; }
int l3_curl_setopt_ptr(void* h,int o,void* v){ l3_setopt_fn f=l3_setopt(); return f?f(h,o,v):-1; }
int l3_curl_setopt_double(void* h,int o,double v){ l3_setopt_fn f=l3_setopt(); return f?f(h,o,v):-1; }
typedef int (*l3_getinfo_fn)(void*, int, ...);
int l3_curl_getinfo_ptr(void* h,int o,void* v){
    static l3_getinfo_fn fn=0;
    if(!fn){ void* lh=l3_open_curl_wrap(); if(lh) fn=(l3_getinfo_fn)dlsym(lh,"curl_easy_getinfo"); }
    return fn?fn(h,o,v):-1;
}

