/* pack.c —— 极速文件夹打包/解包
 *
 * 格式（极简，比 tar 省掉每文件 512 字节头）：
 *   "PACK1" + u32 nfiles + u32 ndirs
 *   每个 dir : u16 len + name(UTF-8)
 *   每个 file: u16 len + name(UTF-8) + u64 size + data
 *
 * 速度要点：
 *   · FindFirstFileExW + FindExInfoBasic + FIND_FIRST_EX_LARGE_FETCH 枚举
 *   · CreateFileW + FILE_FLAG_SEQUENTIAL_SCAN
 *   · 64MB 输出缓冲，攒满才写盘（大幅减少 WriteFile 次数）
 *   · 文件内容直接 ReadFile 进输出缓冲，零额外拷贝
 *
 * 编译： gcc -O3 -o pack.exe pack.c
 * 用法： pack.exe c <文件夹> <输出.pak>
 *        pack.exe d <输入.pak> <输出目录>
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include <shellapi.h>

#define OUTBUF    (64u<<20)      /* 64MB 输出缓冲 */
#define MAGIC     "PACK1"

static double qpc_freq = 0.0;
static inline double qnow(void){
    LARGE_INTEGER t;
    if(qpc_freq==0.0){ LARGE_INTEGER f; QueryPerformanceFrequency(&f); qpc_freq=(double)f.QuadPart; }
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart/qpc_freq;
}

/* ---------- 输出缓冲 ---------- */
typedef struct {
    HANDLE h;
    uint8_t *buf;
    size_t   cap, used;
    uint64_t total;
} Out;

static int out_init(Out *o, const wchar_t *path){
    o->h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if(o->h == INVALID_HANDLE_VALUE) return 0;
    o->buf = (uint8_t*)malloc(OUTBUF);
    if(!o->buf) return 0;
    o->cap = OUTBUF; o->used = 0; o->total = 0;
    return 1;
}
static int out_flush(Out *o){
    if(o->used == 0) return 1;
    DWORD wrote = 0;
    if(!WriteFile(o->h, o->buf, (DWORD)o->used, &wrote, NULL)) return 0;
    if(wrote != (DWORD)o->used) return 0;
    o->total += wrote; o->used = 0;
    return 1;
}
static int out_need(Out *o, size_t n){
    if(o->used + n <= o->cap) return 1;
    if(!out_flush(o)) return 0;
    if(n > o->cap) return 0;      /* 单次请求不能超过缓冲 */
    return 1;
}
static inline void out_u16(Out *o, uint16_t v){ memcpy(o->buf+o->used,&v,2); o->used+=2; }
static inline void out_u32(Out *o, uint32_t v){ memcpy(o->buf+o->used,&v,4); o->used+=4; }
static inline void out_u64(Out *o, uint64_t v){ memcpy(o->buf+o->used,&v,8); o->used+=8; }
static int out_bytes(Out *o, const void *p, size_t n){
    if(!out_need(o, n)) return 0;
    memcpy(o->buf+o->used, p, n); o->used += n; return 1;
}
static void out_close(Out *o){
    out_flush(o);
    if(o->h != INVALID_HANDLE_VALUE) CloseHandle(o->h);
    free(o->buf); o->buf=NULL;
}

/* ---------- UTF-16 → UTF-8 ---------- */
static int w2u8(const wchar_t *w, char *dst, int cap){
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, dst, cap, NULL, NULL);
    if(n <= 1) return 0;
    return n - 1;      /* 去掉结尾 0 */
}

/* ---------- 枚举 ---------- */
typedef struct { wchar_t **v; uint64_t *sz; int n, cap; } WList;
static void wl_add(WList *l, const wchar_t *s, uint64_t size){
    if(l->n >= l->cap){
        l->cap = l->cap ? l->cap*2 : 256;
        l->v  = (wchar_t**)realloc(l->v,  sizeof(wchar_t*)*l->cap);
        l->sz = (uint64_t*)realloc(l->sz, sizeof(uint64_t)*l->cap);
    }
    size_t L = wcslen(s);
    l->v[l->n] = (wchar_t*)malloc((L+1)*sizeof(wchar_t));
    memcpy(l->v[l->n], s, (L+1)*sizeof(wchar_t));
    l->sz[l->n] = size;
    l->n++;
}
static void wl_free(WList *l){
    for(int i=0;i<l->n;i++) free(l->v[i]);
    free(l->v); free(l->sz); l->v=NULL; l->sz=NULL; l->n=l->cap=0;
}

/* 递归枚举：files 收相对路径，dirs 收相对路径 */
static void scan(const wchar_t *root, const wchar_t *rel, WList *files, WList *dirs){
    wchar_t pat[MAX_PATH*2];
    if(rel && rel[0]) _snwprintf(pat, MAX_PATH*2, L"%s\\%s\\*", root, rel);
    else              _snwprintf(pat, MAX_PATH*2, L"%s\\*", root);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd,
                                FindExSearchNameMatch, NULL,
                                FIND_FIRST_EX_LARGE_FETCH);
    if(h == INVALID_HANDLE_VALUE) return;
    do{
        if(!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t sub[MAX_PATH*2];
        if(rel && rel[0]) _snwprintf(sub, MAX_PATH*2, L"%s\\%s", rel, fd.cFileName);
        else              _snwprintf(sub, MAX_PATH*2, L"%s", fd.cFileName);
        if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY){
            wl_add(dirs, sub, 0);
            scan(root, sub, files, dirs);
        } else {
            uint64_t fsz = ((uint64_t)fd.nFileSizeHigh<<32) | fd.nFileSizeLow;
            wl_add(files, sub, fsz);
        }
    } while(FindNextFileW(h, &fd));
    FindClose(h);
}

/* ---------- 打包 ---------- */
static int pack(const wchar_t *srcDir, const wchar_t *outPath){
    wchar_t wsrc[MAX_PATH*2];
    if(wcslen(srcDir) >= MAX_PATH*2){ fprintf(stderr,"path too long\n"); return 0; }
    wcscpy(wsrc, srcDir);
    DWORD attr = GetFileAttributesW(wsrc);
    if(attr == INVALID_FILE_ATTRIBUTES) return 0;

    static wchar_t rootbuf[MAX_PATH*2];
    double t0 = qnow();
    WList files = {0}, dirs = {0};
    if(attr & FILE_ATTRIBUTE_DIRECTORY){
        wcscpy(rootbuf, wsrc);
        scan(wsrc, L"", &files, &dirs);
    } else {
        wcscpy(rootbuf, wsrc);
        wchar_t *sl = wcsrchr(rootbuf, L'\\');
        const wchar_t *bn = wcsrchr(wsrc, L'\\');
        bn = bn ? bn + 1 : wsrc;
        if(sl) *sl = 0; else wcscpy(rootbuf, L".");
        WIN32_FILE_ATTRIBUTE_DATA fa;
        uint64_t sz = 0;
        if(GetFileAttributesExW(wsrc, GetFileExInfoStandard, &fa))
            sz = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        wl_add(&files, bn, sz);
    }
    wcscpy(wsrc, rootbuf);
    double t_scan = qnow() - t0;

    /* 统计 */
    uint64_t total_in = 0;
    for(int i=0;i<files.n;i++) total_in += files.sz[i];

    Out o;
    if(!out_init(&o, outPath)){ fprintf(stderr,"cannot create %ls\n",outPath); return 0; }
    {   /* 预分配：估算输出大小（内容 + 每文件约 40 字节头） */
        uint64_t est = total_in + (uint64_t)(files.n + dirs.n) * 48 + 64;
        LARGE_INTEGER li; li.QuadPart = (LONGLONG)est;
        SetFilePointerEx(o.h, li, NULL, FILE_BEGIN);
        SetEndOfFile(o.h);
        SetFilePointerEx(o.h, (LARGE_INTEGER){0}, NULL, FILE_BEGIN);
    }

    size_t mlen = strlen(MAGIC);
    out_bytes(&o, MAGIC, mlen);
    out_u32(&o, (uint32_t)files.n);
    out_u32(&o, (uint32_t)dirs.n);

    char u8[MAX_PATH*4];
    /* 目录先写 */
    for(int i=0;i<dirs.n;i++){
        int L = w2u8(dirs.v[i], u8, sizeof(u8));
        if(!out_need(&o, 2+(size_t)L)) { fprintf(stderr,"overflow\n"); out_close(&o); DeleteFileW(outPath); return 0; }
        out_u16(&o, (uint16_t)L);
        out_bytes(&o, u8, (size_t)L);
    }

    /* 文件 */
    int err = 0;
    for(int i=0;i<files.n && !err;i++){
        wchar_t full[MAX_PATH*2];
        _snwprintf(full, MAX_PATH*2, L"%s\\%s", wsrc, files.v[i]);

        HANDLE h = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if(h == INVALID_HANDLE_VALUE){
            /* 头部已经写了 files.n，跳过会让归档条目数对不上 → 解包错位。
             * 所以不能跳过：直接失败并删掉半成品输出。 */
            fprintf(stderr,"cannot open %ls\n", files.v[i]); err=1; break;
        }
        uint64_t sz = files.sz[i];

        int L = w2u8(files.v[i], u8, sizeof(u8));
        if(!out_need(&o, 2+(size_t)L+8)){ fprintf(stderr,"overflow\n"); err=1; break; }
        out_u16(&o, (uint16_t)L);
        out_bytes(&o, u8, (size_t)L);
        out_u64(&o, sz);

        /* 内容直接读进输出缓冲；超过缓冲则分段 */
        uint64_t left = sz;
        while(left > 0){
            if(!out_need(&o, 1)){ err=1; break; }
            size_t room = o.cap - o.used;
            if(room > (4u<<20)) room = 4u<<20;
            DWORD want = (DWORD)((left < room) ? left : room);
            DWORD got = 0;
            if(!ReadFile(h, o.buf + o.used, want, &got, NULL) || got == 0){
                fprintf(stderr,"read fail %ls\n", files.v[i]); err=1; break;
            }
            o.used += got; left -= got;
            if(o.used == o.cap && !out_flush(&o)){ err=1; break; }
        }
        CloseHandle(h);
    }
    out_close(&o);
    int nfiles = files.n, ndirs = dirs.n;
    wl_free(&files); wl_free(&dirs);
    if(err){ DeleteFileW(outPath); fprintf(stderr,"aborted: partial output removed\n"); return 0; }

    double dt = qnow() - t0;
    printf("files=%d dirs=%d\n", nfiles, ndirs);
    printf("in  : %llu bytes\n", (unsigned long long)total_in);
    printf("out : %llu bytes\n", (unsigned long long)o.total);
    printf("time: %.2f s  (scan %.2f s)\n", dt, t_scan);
    printf("speed: %.0f MB/s\n", dt>0 ? total_in/dt/1048576.0 : 0);
    return err ? 0 : 1;
}

/* ---------- 解包 ---------- */
typedef struct { HANDLE h; uint8_t *buf; size_t cap, pos, end; } In;
static int in_init(In *i, const wchar_t *path){
    i->h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if(i->h == INVALID_HANDLE_VALUE) return 0;
    i->cap = 8u<<20; i->buf=(uint8_t*)malloc(i->cap);
    i->pos = i->end = 0;
    return i->buf != NULL;
}
static int in_fill(In *i){
    DWORD got = 0;
    if(!ReadFile(i->h, i->buf, (DWORD)i->cap, &got, NULL) || got == 0) return 0;
    i->pos = 0; i->end = got; return 1;
}
static int in_read(In *i, void *dst, size_t n){
    uint8_t *d = (uint8_t*)dst;
    while(n > 0){
        if(i->pos == i->end){ if(!in_fill(i)) return 0; }
        size_t avail = i->end - i->pos;
        size_t take = (n < avail) ? n : avail;
        if(d){ memcpy(d, i->buf + i->pos, take); d += take; }
        i->pos += take; n -= take;
    }
    return 1;
}
static int in_u16(In *i, uint16_t *v){ return in_read(i, v, 2); }
static int in_u32(In *i, uint32_t *v){ return in_read(i, v, 4); }
static int in_u64(In *i, uint64_t *v){ return in_read(i, v, 8); }

static void mkdirs(const wchar_t *p){
    wchar_t tmp[MAX_PATH*2];
    wcsncpy(tmp, p, MAX_PATH*2-1); tmp[MAX_PATH*2-1]=0;
    for(wchar_t *q=tmp; *q; q++){
        if(*q==L'\\' || *q==L'/'){
            wchar_t c=*q; *q=0;
            if(wcslen(tmp)>0) CreateDirectoryW(tmp, NULL);
            *q=c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static int unpack(const wchar_t *inPath, const wchar_t *outDir){
    In in;
    if(!in_init(&in, inPath)){ fprintf(stderr,"cannot open %ls\n",inPath); return 0; }
    char magic[8] = {0};
    if(!in_read(&in, magic, 5) || memcmp(magic, MAGIC, 5)){ fprintf(stderr,"bad magic\n"); return 0; }
    uint32_t nf=0, nd=0;
    if(!in_u32(&in,&nf) || !in_u32(&in,&nd)){ fprintf(stderr,"truncated\n"); return 0; }

    wchar_t wout[MAX_PATH*2];
    if(wcslen(outDir) >= MAX_PATH*2){ fprintf(stderr,"path too long\n"); return 0; }
    wcscpy(wout, outDir);
    mkdirs(wout);

    char u8[MAX_PATH*4];
    wchar_t full[MAX_PATH*2];
    double t0 = qnow();
    uint64_t total = 0;
    int err = 0;

    for(uint32_t i=0;i<nd && !err;i++){
        uint16_t L=0;
        if(!in_u16(&in,&L) || L==0 || L>=sizeof(u8)){ err=1; break; }
        if(!in_read(&in,u8,L)){ err=1; break; }
        u8[L]=0;
        wchar_t wrel[MAX_PATH*2];
        MultiByteToWideChar(CP_UTF8, 0, u8, -1, wrel, MAX_PATH*2);
        _snwprintf(full, MAX_PATH*2, L"%s\\%s", wout, wrel);
        mkdirs(full);
    }

    for(uint32_t i=0;i<nf && !err;i++){
        uint16_t L=0; uint64_t sz=0;
        if(!in_u16(&in,&L) || L==0 || L>=sizeof(u8)){ err=1; break; }
        if(!in_read(&in,u8,L)){ err=1; break; }
        u8[L]=0;
        if(!in_u64(&in,&sz)){ err=1; break; }

        wchar_t wrel[MAX_PATH*2];
        MultiByteToWideChar(CP_UTF8, 0, u8, -1, wrel, MAX_PATH*2);
        _snwprintf(full, MAX_PATH*2, L"%s\\%s", wout, wrel);
        /* 建父目录 */
        /* 目录已在头部建好，无需逐文件 mkdirs（这是解包慢的主因） */

        HANDLE h = CreateFileW(full, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if(h == INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot create %ls\n",full); err=1; break; }
        uint64_t left = sz;
        while(left > 0){
            if(in.pos == in.end){ if(!in_fill(&in)){ err=1; break; } }
            size_t avail = in.end - in.pos;
            DWORD take = (DWORD)((left < avail) ? left : avail);
            DWORD wrote = 0;
            WriteFile(h, in.buf+in.pos, take, &wrote, NULL);
            in.pos += wrote; left -= wrote; total += wrote;
        }
        CloseHandle(h);
    }
    CloseHandle(in.h); free(in.buf);
    double dt = qnow() - t0;
    printf("restored %u files, %llu bytes\n", nf, (unsigned long long)total);
    printf("time: %.2f s  speed %.0f MB/s\n", dt, dt>0?total/dt/1048576.0:0);
    return err ? 0 : 1;
}

int main(void){
    int argc=0;
    wchar_t **argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if(!argv){ fprintf(stderr,"cannot read command line\n"); return 1; }
    int rc=1;
    if(argc < 4){
        fprintf(stderr,"usage:\n  zfuse-pack c <folder> <out.pak>\n  zfuse-pack d <in.pak> <out-dir>\n");
    }else if(argv[1][0]==L'c'){
        rc = pack(argv[2], argv[3]) ? 0 : 1;
    }else if(argv[1][0]==L'd'){
        rc = unpack(argv[2], argv[3]) ? 0 : 1;
    }else{
        fprintf(stderr,"unknown cmd\n");
    }
    LocalFree(argv);
    return rc;
}
