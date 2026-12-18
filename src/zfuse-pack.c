/* pack.c —— 极速文件夹打包/解包（v1.4.1：PAK2 加密 + 事务式输出 + 路径/枚举校验）
 *
 * 明文格式（极简，比 tar 省掉每文件 512 字节头）：
 *   "PACK1" + u32 nfiles + u32 ndirs
 *   每个 dir : u16 len + name(UTF-8)
 *   每个 file: u16 len + name(UTF-8) + u64 size + data
 *
 * 加密格式（PAK2）：
 *   52 字节容器头（见 zfuse-crypto.h，魔数 "PAK2"）
 *   随后把明文流切成若干块，每块：
 *     u32 len（明文长度，≤ OUTBUF）、u32 保留=0、[len] 字节密文（AES-256-CTR）、[32] 字节 HMAC-SHA256
 *   块号从 0 起，作为计数器块与 HMAC 输入的一部分；块里仍是连续的 PACK1 字节流。
 *   口令来自环境变量 ZFUSE_PASS（推荐），或传 -e 后在控制台无回显输入。
 *
 * 事务与保护：
 *   · 压缩先写同目录临时文件 <out>.zfuse-tmp-…，完整写完（且长度截回实际值）才改名提交；
 *     失败或中止只删临时文件，已有目标保持原样。已存在的目标要覆盖必须显式传 -y。
 *   · 解包到新目录/空目录时先写同父目录的暂存目录，全部成功才改名；写入非空目录必须 -y。
 *   · 枚举失败、单文件属性读取失败、重解析点都会报错退出，不再静默漏文件。
 *   · 拒绝归档里的绝对路径、盘符/冒号、"."/".."、空组件、NUL、非法字符、
 *     保留设备名与歧义尾缀；整棵目录树在提交前都在暂存区，失败不留半成品。
 *
 * 编译： gcc -O3 -o pack.exe pack.c zfuse-crypto.c -lshell32 -lbcrypt
 * 用法： pack.exe c <文件夹> <输出.pak> [-e] [-y]
 *        pack.exe d <输入.pak> <输出目录> [-y]
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <wctype.h>
#include <errno.h>
#include <limits.h>
#include <windows.h>
#include <shellapi.h>
#include "zfuse-crypto.h"

#define OUTBUF    (64u<<20)      /* 64MB 输出缓冲 */
#define MAGIC     "PACK1"
#define ZFUSE_VERSION "1.6.0"
#define PMAX      (MAX_PATH*2)

static int g_pen = 0;            /* 压缩侧：是否加密 */
static ZfCrypto g_pcrypto;
static uint8_t g_phdr[ZFUSE_CRYPTO_HDR];

static double qpc_freq = 0.0;
static inline double qnow(void){
    LARGE_INTEGER t;
    if(qpc_freq==0.0){ LARGE_INTEGER f; QueryPerformanceFrequency(&f); qpc_freq=(double)f.QuadPart; }
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart/qpc_freq;
}

/* ---------- 路径与目录小工具 ---------- */
static int comp_is_reserved(const uint8_t *s, size_t n){
    static const char *dev[]={"con","prn","aux","nul","com1","com2","com3","com4","com5",
                              "com6","com7","com8","com9","lpt1","lpt2","lpt3","lpt4",
                              "lpt5","lpt6","lpt7","lpt8","lpt9",NULL};
    size_t bl=0;
    while(bl<n && s[bl]!='.') bl++;
    if(bl<3 || bl>4) return 0;
    for(int d=0;dev[d];d++){
        if(strlen(dev[d])!=bl) continue;
        size_t k;
        for(k=0;k<bl;k++){
            uint8_t c=s[k];
            if(c>='A'&&c<='Z') c=(uint8_t)(c+32);
            if(c!=(uint8_t)dev[d][k]) break;
        }
        if(k==bl) return 1;
    }
    return 0;
}
static int u8rel_ok(const uint8_t *s, size_t L){
    size_t i, compstart=0;
    if(L==0 || L>60000) return 0;
    if(s[0]=='\\' || s[0]=='/') return 0;
    for(i=0;i<=L;i++){
        uint8_t ch=(i<L)?s[i]:(uint8_t)'/';
        if(i<L){
            if(ch==0 || ch<0x20 || ch==':' || ch=='<' || ch=='>' || ch=='"' || ch=='|' || ch=='?' || ch=='*')
                return 0;
        }
        if(ch=='\\' || ch=='/'){
            size_t clen=i-compstart;
            if(clen==0) return 0;
            if(clen==1 && s[compstart]=='.') return 0;
            if(clen==2 && s[compstart]=='.' && s[compstart+1]=='.') return 0;
            if(s[i-1]=='.' || s[i-1]==' ') return 0;
            if(comp_is_reserved(s+compstart,clen)) return 0;
            compstart=i+1;
        }
    }
    return 1;
}

static void rmtree(const wchar_t *p){
    wchar_t pat[PMAX];
    size_t n=wcslen(p);
    if(n+3>=PMAX) return;
    memcpy(pat,p,(n+1)*sizeof(wchar_t));
    pat[n]=L'\\'; pat[n+1]=L'*'; pat[n+2]=0;
    WIN32_FIND_DATAW fd;
    HANDLE h=FindFirstFileExW(pat,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
    if(h!=INVALID_HANDLE_VALUE){
        do{
            if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L"..")) continue;
            wchar_t sub[PMAX];
            size_t nl=wcslen(fd.cFileName);
            if(n+1+nl+1>=PMAX) continue;
            memcpy(sub,p,(n+1)*sizeof(wchar_t));
            sub[n]=L'\\';
            memcpy(sub+n+1,fd.cFileName,(nl+1)*sizeof(wchar_t));
            if((fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)){
                rmtree(sub);
            } else {
                SetFileAttributesW(sub,FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(sub);
            }
        }while(FindNextFileW(h,&fd));
        FindClose(h);
    }
    RemoveDirectoryW(p);
}

static int full_path_w(const wchar_t *in, wchar_t *out, size_t cap, int lower){
    DWORD n=GetFullPathNameW(in,(DWORD)cap,out,NULL);
    if(n==0||n>=cap) return 0;
    size_t L=wcslen(out);
    while(L>1 && (out[L-1]==L'\\'||out[L-1]==L'/')) out[--L]=0;
    if(lower) for(size_t i=0;i<L;i++) out[i]=(wchar_t)towlower(out[i]);
    return 1;
}
static int same_existing_obj(const wchar_t *a, const wchar_t *b){
    HANDLE ha=CreateFileW(a,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                          NULL,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,NULL);
    if(ha==INVALID_HANDLE_VALUE) return 0;
    int same=0;
    HANDLE hb=CreateFileW(b,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                          NULL,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,NULL);
    if(hb!=INVALID_HANDLE_VALUE){
        BY_HANDLE_FILE_INFORMATION ia,ib;
        if(GetFileInformationByHandle(ha,&ia)&&GetFileInformationByHandle(hb,&ib))
            same = ia.dwVolumeSerialNumber==ib.dwVolumeSerialNumber &&
                   ia.nFileIndexHigh==ib.nFileIndexHigh && ia.nFileIndexLow==ib.nFileIndexLow;
        CloseHandle(hb);
    }
    CloseHandle(ha);
    return same;
}
static int output_conflicts_with_source(const wchar_t *wsrc, const wchar_t *wout, int src_is_dir){
    wchar_t sa[PMAX],ta[PMAX],sb[PMAX],tb[PMAX];
    if(!full_path_w(wsrc,sa,PMAX,1)||!full_path_w(wout,ta,PMAX,1)) return 1;
    if(!full_path_w(wsrc,sb,PMAX,0)||!full_path_w(wout,tb,PMAX,0)) return 1;
    if(wcscmp(sa,ta)==0) return 1;
    if(same_existing_obj(sb,tb)) return 1;
    if(src_is_dir){
        size_t sl=wcslen(sa);
        if(wcsncmp(ta,sa,sl)==0 && ta[sl]==L'\\') return 1;
    }
    return 0;
}
/* 在 base 后面拼 ".zfuse-tmp-<pid>-<rnd8>" */
static int make_temp_name(const wchar_t *base, wchar_t *out, size_t cap){
    uint8_t rnd[4];
    if(zfuse_random(rnd,4)!=0) return 0;
    int n=_snwprintf(out,cap,L"%s.zfuse-tmp-%lx-%02x%02x%02x%02x",base,
                     (unsigned long)GetCurrentProcessId(),rnd[0],rnd[1],rnd[2],rnd[3]);
    return n>0 && (size_t)n<cap;
}
static void mkdirs(const wchar_t *p){
    wchar_t tmp[PMAX];
    wcsncpy(tmp, p, PMAX-1); tmp[PMAX-1]=0;
    for(wchar_t *q=tmp; *q; q++){
        if(*q==L'\\' || *q==L'/'){
            wchar_t c=*q; *q=0;
            if(wcslen(tmp)>0 && tmp[wcslen(tmp)-1]!=L':') CreateDirectoryW(tmp, NULL);
            *q=c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

/* 解包输出目录策略（与 zfuse-core 同规则）：
 *   目标不存在 / 存在且为空 → 先写同父目录的暂存目录，成功后改名提交；
 *   目标存在且非空         → 必须 force，才允许直接合并写入（非原子，失败可能留下已写文件）。 */
static int prepare_outdir(const wchar_t *outDir, int force, wchar_t *wroot, wchar_t *destp,
                          int *staging, int *existed_empty, wchar_t *stagep){
    wchar_t dest[PMAX];
    size_t dl=wcslen(outDir);
    if(dl==0 || dl>=PMAX-48){ fprintf(stderr,"bad output path\n"); return -1; }
    memcpy(dest,outDir,(dl+1)*sizeof(wchar_t));
    while(dl>1 && (dest[dl-1]==L'\\'||dest[dl-1]==L'/')) dest[--dl]=0;
    wcscpy(destp,dest);
    *staging=0; *existed_empty=0; stagep[0]=0;
    DWORD oat=GetFileAttributesW(dest);
    if(oat!=INVALID_FILE_ATTRIBUTES){
        if(!(oat & FILE_ATTRIBUTE_DIRECTORY)){ fprintf(stderr,"output path is a file\n"); return -1; }
        int nonempty=0;
        wchar_t pat[PMAX];
        if(dl+3>=PMAX){ fprintf(stderr,"bad output path\n"); return -1; }
        memcpy(pat,dest,(dl+1)*sizeof(wchar_t));
        pat[dl]=L'\\'; pat[dl+1]=L'*'; pat[dl+2]=0;
        WIN32_FIND_DATAW fd;
        HANDLE h=FindFirstFileExW(pat,FindExInfoBasic,&fd,FindExSearchNameMatch,NULL,FIND_FIRST_EX_LARGE_FETCH);
        if(h!=INVALID_HANDLE_VALUE){
            do{ if(wcscmp(fd.cFileName,L".")&&wcscmp(fd.cFileName,L"..")){ nonempty=1; break; } }while(FindNextFileW(h,&fd));
            FindClose(h);
        } else {
            DWORD e=GetLastError();
            if(e!=ERROR_FILE_NOT_FOUND && e!=ERROR_NO_MORE_FILES){ fprintf(stderr,"cannot list output directory\n"); return -1; }
        }
        if(nonempty){
            if(!force){ fprintf(stderr,"output directory not empty (use -y to merge)\n"); return -1; }
            wcscpy(wroot,dest);
            return 0;
        }
        *staging=1; *existed_empty=1;
    } else {
        *staging=1;
    }
    {
        wchar_t parent[PMAX];
        memcpy(parent,dest,(dl+1)*sizeof(wchar_t));
        wchar_t *sl=wcsrchr(parent,L'\\');
        wchar_t *sl2=wcsrchr(parent,L'/');
        if(sl2>sl) sl=sl2;
        if(sl){ *sl=0; size_t pl=wcslen(parent); if(pl>0 && parent[pl-1]!=L':') mkdirs(parent); }
    }
    for(int attempt=0;attempt<8;attempt++){
        wchar_t tmp[PMAX];
        if(!make_temp_name(dest,tmp,PMAX)){ fprintf(stderr,"bad output path\n"); return -1; }
        if(CreateDirectoryW(tmp,NULL)){ wcscpy(stagep,tmp); wcscpy(wroot,tmp); return 0; }
        if(GetLastError()!=ERROR_ALREADY_EXISTS){ fprintf(stderr,"cannot create staging directory\n"); return -1; }
    }
    fprintf(stderr,"cannot create staging directory\n");
    return -1;
}

/* ---------- 输出缓冲（事务式） ---------- */
typedef struct {
    HANDLE h;
    uint8_t *buf;
    size_t   cap, used;
    uint64_t total;
    int      enc;
    uint32_t nchunk;
    wchar_t  finalp[PMAX];
    wchar_t  tempp[PMAX];
} Out;

static int out_init(Out *o, const wchar_t *finalPath){
    memset(o,0,sizeof(*o));
    o->h=INVALID_HANDLE_VALUE;
    if(wcslen(finalPath)>=PMAX) return 0;
    wcscpy(o->finalp,finalPath);
    for(int attempt=0;attempt<8;attempt++){
        if(!make_temp_name(o->finalp,o->tempp,PMAX)) return 0;
        o->h=CreateFileW(o->tempp,GENERIC_WRITE,0,NULL,CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
        if(o->h!=INVALID_HANDLE_VALUE) break;
        if(GetLastError()!=ERROR_FILE_EXISTS && GetLastError()!=ERROR_ALREADY_EXISTS) return 0;
    }
    if(o->h==INVALID_HANDLE_VALUE) return 0;
    o->buf=(uint8_t*)malloc(OUTBUF);
    if(!o->buf){ CloseHandle(o->h); DeleteFileW(o->tempp); o->h=INVALID_HANDLE_VALUE; return 0; }
    o->cap=OUTBUF; o->used=0; o->total=0; o->enc=g_pen; o->nchunk=0;
    return 1;
}
static int out_flush(Out *o){
    DWORD wrote=0;
    if(o->used==0) return 1;
    if(o->enc){
        uint8_t hd[8], tag[ZFUSE_CRYPTO_TAG];
        uint32_t n=(uint32_t)o->used;
        memcpy(hd,&n,4); memset(hd+4,0,4);
        zfuse_crypto_ctr(&g_pcrypto,o->nchunk,o->buf,o->used);
        zfuse_crypto_tag(&g_pcrypto,o->nchunk,hd,o->buf,o->used,tag);
        if(!WriteFile(o->h,hd,8,&wrote,NULL)||wrote!=8) return 0;
        if(!WriteFile(o->h,o->buf,(DWORD)o->used,&wrote,NULL)||wrote!=(DWORD)o->used) return 0;
        if(!WriteFile(o->h,tag,ZFUSE_CRYPTO_TAG,&wrote,NULL)||wrote!=ZFUSE_CRYPTO_TAG) return 0;
        o->total+=8+(uint64_t)o->used+ZFUSE_CRYPTO_TAG;
        o->nchunk++;
        o->used=0;
        return 1;
    }
    if(!WriteFile(o->h,o->buf,(DWORD)o->used,&wrote,NULL)) return 0;
    if(wrote!=(DWORD)o->used) return 0;
    o->total+=wrote; o->used=0;
    return 1;
}
static int out_need(Out *o, size_t n){
    if(o->used+n<=o->cap) return 1;
    if(!out_flush(o)) return 0;
    if(n>o->cap) return 0;
    return 1;
}
static inline void out_u16(Out *o, uint16_t v){ memcpy(o->buf+o->used,&v,2); o->used+=2; }
static inline void out_u32(Out *o, uint32_t v){ memcpy(o->buf+o->used,&v,4); o->used+=4; }
static inline void out_u64(Out *o, uint64_t v){ memcpy(o->buf+o->used,&v,8); o->used+=8; }
static int out_bytes(Out *o, const void *p, size_t n){
    if(!out_need(o,n)) return 0;
    memcpy(o->buf+o->used,p,n); o->used+=n; return 1;
}
/* 收尾：刷完缓冲、按实际字节数截短并关闭。返回 1 表示全部成功；不改名也不删文件。 */
static int out_finish(Out *o){
    int ok=out_flush(o);
    if(o->h!=INVALID_HANDLE_VALUE){
        if(ok && o->total>0){
            LARGE_INTEGER li; li.QuadPart=(LONGLONG)o->total;
            if(!SetFilePointerEx(o->h,li,NULL,FILE_BEGIN)) ok=0;
            else if(!SetEndOfFile(o->h)) ok=0;
        }
        if(!CloseHandle(o->h)) ok=0;
        o->h=INVALID_HANDLE_VALUE;
    }
    free(o->buf); o->buf=NULL;
    return ok;
}
/* 放弃：不刷缓冲，关句柄并删掉临时文件；已有目标绝不动 */
static void out_abort(Out *o){
    if(o->h!=INVALID_HANDLE_VALUE){ CloseHandle(o->h); o->h=INVALID_HANDLE_VALUE; }
    free(o->buf); o->buf=NULL;
    if(o->tempp[0]){ DeleteFileW(o->tempp); o->tempp[0]=0; }
}
/* 提交：临时文件改名为最终目标。成功返回 1；失败删临时文件返回 0 */
static int out_commit(Out *o, int force){
    if(!MoveFileExW(o->tempp,o->finalp,force?MOVEFILE_REPLACE_EXISTING:0)){
        fprintf(stderr,"cannot commit output (error %lu); existing file left untouched\n",(unsigned long)GetLastError());
        DeleteFileW(o->tempp);
        o->tempp[0]=0;
        return 0;
    }
    o->tempp[0]=0;
    return 1;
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

/* 递归枚举：返回 0 正常，-1 失败（已打印原因）。空目录（ERROR_FILE_NOT_FOUND）算正常。 */
static int scan(const wchar_t *root, const wchar_t *rel, WList *files, WList *dirs){
    wchar_t pat[PMAX];
    int pn;
    if(rel && rel[0]) pn=_snwprintf(pat,PMAX,L"%s\\%s\\*",root,rel);
    else              pn=_snwprintf(pat,PMAX,L"%s\\*",root);
    if(pn<0 || pn>=PMAX){ fprintf(stderr,"path too long\n"); return -1; }

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL,
                                FIND_FIRST_EX_LARGE_FETCH);
    if(h == INVALID_HANDLE_VALUE){
        DWORD e=GetLastError();
        if(e==ERROR_FILE_NOT_FOUND) return 0;
        fprintf(stderr,"cannot list directory (error %lu): %ls\n",(unsigned long)e,pat);
        return -1;
    }
    int rc=0;
    for(;;){
        if(wcscmp(fd.cFileName,L".") && wcscmp(fd.cFileName,L"..")){
            if(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT){
                fprintf(stderr,"unsupported reparse point: %ls\n",fd.cFileName);
                rc=-1; break;
            }
            wchar_t sub[PMAX];
            int sn;
            if(rel && rel[0]) sn=_snwprintf(sub,PMAX,L"%s\\%s",rel,fd.cFileName);
            else              sn=_snwprintf(sub,PMAX,L"%s",fd.cFileName);
            if(sn<0 || sn>=PMAX){ fprintf(stderr,"path too long\n"); rc=-1; break; }
            if(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY){
                wl_add(dirs,sub,0);
                if(scan(root,sub,files,dirs)!=0){ rc=-1; break; }
            } else {
                uint64_t fsz=((uint64_t)fd.nFileSizeHigh<<32)|fd.nFileSizeLow;
                wl_add(files,sub,fsz);
            }
        }
        if(!FindNextFileW(h,&fd)){
            DWORD e=GetLastError();
            if(e!=ERROR_NO_MORE_FILES){ fprintf(stderr,"directory enumeration failed (error %lu)\n",(unsigned long)e); rc=-1; }
            break;
        }
    }
    FindClose(h);
    return rc;
}

/* ---------- 打包 ---------- */
static int pack(const wchar_t *srcDir, const wchar_t *outPath,
                const uint8_t *pw, size_t pwlen, uint32_t kdf_iters, int force){
    wchar_t wsrc[PMAX];
    size_t slen=wcslen(srcDir);
    if(slen>=PMAX){ fprintf(stderr,"path too long\n"); return 0; }
    wcscpy(wsrc,srcDir);
    DWORD attr=GetFileAttributesW(wsrc);
    if(attr==INVALID_FILE_ATTRIBUTES){ fprintf(stderr,"path not found\n"); return 0; }
    int src_is_dir=(attr & FILE_ATTRIBUTE_DIRECTORY)?1:0;
    if(src_is_dir && (attr & FILE_ATTRIBUTE_REPARSE_POINT)){ fprintf(stderr,"unsupported reparse point: source root\n"); return 0; }

    if(output_conflicts_with_source(wsrc,outPath,src_is_dir)){
        fprintf(stderr,"output path conflicts with source (same file or inside source folder)\n");
        return 0;
    }
    {
        DWORD oat=GetFileAttributesW(outPath);
        if(oat!=INVALID_FILE_ATTRIBUTES){
            if(oat & FILE_ATTRIBUTE_DIRECTORY){ fprintf(stderr,"output path is a directory\n"); return 0; }
            if(!force){ fprintf(stderr,"output exists (use -y to overwrite)\n"); return 0; }
        }
    }

    g_pen=0;
    memset(&g_pcrypto,0,sizeof(g_pcrypto));
    if(pwlen>0){
        if(zfuse_crypto_seal_header((const uint8_t*)"PAK2",pw,pwlen,kdf_iters,g_phdr,&g_pcrypto)!=0){
            fprintf(stderr,"encryption setup failed\n");
            return 0;
        }
        g_pen=1;
    }

    static wchar_t rootbuf[PMAX];
    double t0=qnow();
    WList files={0},dirs={0};
    if(src_is_dir){
        wcscpy(rootbuf,wsrc);
        if(scan(wsrc,L"",&files,&dirs)!=0){ wl_free(&files); wl_free(&dirs); if(g_pen) zfuse_crypto_wipe(&g_pcrypto); return 0; }
    }else{
        wcscpy(rootbuf,wsrc);
        wchar_t *sl=wcsrchr(rootbuf,L'\\');
        const wchar_t *bn=wcsrchr(wsrc,L'\\');
        bn=bn?bn+1:wsrc;
        if(sl) *sl=0; else wcscpy(rootbuf,L".");
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if(!GetFileAttributesExW(wsrc,GetFileExInfoStandard,&fa)){ fprintf(stderr,"cannot read file attributes\n"); return 0; }
        if(fa.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT){ fprintf(stderr,"unsupported reparse point: %ls\n",wsrc); return 0; }
        uint64_t sz=((uint64_t)fa.nFileSizeHigh<<32)|fa.nFileSizeLow;
        wl_add(&files,bn,sz);
    }
    wcscpy(wsrc,rootbuf);
    double t_scan=qnow()-t0;

    uint64_t total_in=0;
    for(int i=0;i<files.n;i++) total_in+=files.sz[i];

    Out o;
    if(!out_init(&o,outPath)){ fprintf(stderr,"cannot create output\n"); wl_free(&files); wl_free(&dirs); if(g_pen) zfuse_crypto_wipe(&g_pcrypto); return 0; }
    {   /* 预分配（写在临时文件上）：估算输出大小 + 加密容器与分块标签 */
        uint64_t est=total_in+(uint64_t)(files.n+dirs.n)*48+64;
        if(g_pen) est+=ZFUSE_CRYPTO_HDR+(total_in/OUTBUF+1)*(8+ZFUSE_CRYPTO_TAG);
        LARGE_INTEGER li; li.QuadPart=(LONGLONG)est;
        if(!SetFilePointerEx(o.h,li,NULL,FILE_BEGIN) || !SetEndOfFile(o.h) ||
           !SetFilePointerEx(o.h,(LARGE_INTEGER){0},NULL,FILE_BEGIN)){
            fprintf(stderr,"cannot size output\n"); out_abort(&o); wl_free(&files); wl_free(&dirs); if(g_pen) zfuse_crypto_wipe(&g_pcrypto); return 0;
        }
    }
    if(g_pen){
        DWORD wrote=0;
        if(!WriteFile(o.h,g_phdr,ZFUSE_CRYPTO_HDR,&wrote,NULL)||wrote!=ZFUSE_CRYPTO_HDR){
            fprintf(stderr,"cannot write header\n");
            out_abort(&o); wl_free(&files); wl_free(&dirs); zfuse_crypto_wipe(&g_pcrypto); return 0;
        }
        o.total=ZFUSE_CRYPTO_HDR;
    }

    int err=0;
    size_t mlen=strlen(MAGIC);
    if(!out_bytes(&o,MAGIC,mlen) || !out_need(&o,8)){ fprintf(stderr,"overflow\n"); err=1; }
    if(!err){ out_u32(&o,(uint32_t)files.n); out_u32(&o,(uint32_t)dirs.n); }

    char u8[PMAX*2];
    for(int i=0;i<dirs.n && !err;i++){
        int L=w2u8(dirs.v[i],u8,sizeof(u8));
        if(L<=0 || !out_need(&o,2+(size_t)L)){ fprintf(stderr,"overflow\n"); err=1; break; }
        out_u16(&o,(uint16_t)L);
        out_bytes(&o,u8,(size_t)L);
    }
    for(int i=0;i<files.n && !err;i++){
        wchar_t full[PMAX];
        int fn=_snwprintf(full,PMAX,L"%s\\%s",wsrc,files.v[i]);
        if(fn<0 || fn>=PMAX){ fprintf(stderr,"path too long: %ls\n",files.v[i]); err=1; break; }
        HANDLE h=CreateFileW(full,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
        if(h==INVALID_HANDLE_VALUE){
            fprintf(stderr,"cannot open %ls\n",files.v[i]); err=1; break;
        }
        uint64_t sz=files.sz[i];
        int L=w2u8(files.v[i],u8,sizeof(u8));
        if(L<=0 || !out_need(&o,2+(size_t)L+8)){ fprintf(stderr,"overflow\n"); CloseHandle(h); err=1; break; }
        out_u16(&o,(uint16_t)L);
        out_bytes(&o,u8,(size_t)L);
        out_u64(&o,sz);
        uint64_t left=sz;
        while(left>0){
            if(!out_need(&o,1)){ fprintf(stderr,"write failed\n"); err=1; break; }
            size_t room=o.cap-o.used;
            if(room>(4u<<20)) room=4u<<20;
            DWORD want=(DWORD)((left<room)?left:room);
            DWORD got=0;
            if(!ReadFile(h,o.buf+o.used,want,&got,NULL)||got==0){
                fprintf(stderr,"read fail %ls\n",files.v[i]); err=1; break;
            }
            o.used+=got; left-=got;
            if(o.used==o.cap && !out_flush(&o)){ fprintf(stderr,"write failed\n"); err=1; break; }
        }
        CloseHandle(h);
    }

    uint32_t iters_saved=(uint32_t)g_pcrypto.iters;
    int ok=0;
    if(!err){
        ok=out_finish(&o);
        if(!ok) fprintf(stderr,"write failed (final flush/close)\n");
        if(ok) ok=out_commit(&o,force);
    } else {
        out_abort(&o);       /* 只删临时文件；已有目标保持原样 */
    }
    int nfiles=files.n,ndirs=dirs.n;
    wl_free(&files); wl_free(&dirs);
    if(g_pen) zfuse_crypto_wipe(&g_pcrypto);
    if(!ok) return 0;

    double dt=qnow()-t0;
    printf("files=%d dirs=%d\n",nfiles,ndirs);
    printf("in  : %llu bytes\n",(unsigned long long)total_in);
    printf("out : %llu bytes\n",(unsigned long long)o.total);
    if(g_pen) printf("encrypt: PAK2 AES-256-CTR + HMAC-SHA256 (PBKDF2 %u rounds)\n",(unsigned)iters_saved);
    printf("time: %.2f s  (scan %.2f s)\n",dt,t_scan);
    printf("speed: %.0f MB/s\n",dt>0 ? total_in/dt/1048576.0 : 0);
    return 1;
}

/* ---------- 解包 ---------- */
typedef struct {
    HANDLE h;
    uint8_t *buf;
    size_t cap, pos, end;
    int enc, err;            /* err: 1 读失败/格式坏 / 2 认证失败 */
    uint32_t nchunk;
    ZfCrypto crypto;
} In;
static int in_open(In *i, const wchar_t *path){
    memset(i,0,sizeof(*i));
    i->h=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                     FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    return i->h!=INVALID_HANDLE_VALUE;
}
static int in_fill(In *i){
    DWORD got=0;
    if(i->enc){
        uint8_t hd[8],tag[ZFUSE_CRYPTO_TAG];
        uint32_t n; size_t g=0;
        for(;;){
            DWORD r2=0;
            if(!ReadFile(i->h,hd+g,(DWORD)(8-g),&r2,NULL)){ i->err=1; return 0; }
            if(r2==0){ if(g==0) return 0; i->err=1; return 0; }
            g+=r2; if(g==8) break;
        }
        memcpy(&n,hd,4);
        if(n==0||n>i->cap){ i->err=1; return 0; }
        if(hd[4]|hd[5]|hd[6]|hd[7]){ i->err=1; return 0; }
        g=0; while(g<n){ DWORD r2=0; if(!ReadFile(i->h,i->buf+g,(DWORD)(n-g),&r2,NULL)||r2==0){ i->err=1; return 0; } g+=r2; }
        g=0; while(g<ZFUSE_CRYPTO_TAG){ DWORD r2=0; if(!ReadFile(i->h,tag+g,(DWORD)(ZFUSE_CRYPTO_TAG-g),&r2,NULL)||r2==0){ i->err=1; return 0; } g+=r2; }
        if(zfuse_crypto_verify(&i->crypto,i->nchunk,hd,i->buf,n,tag)!=0){ i->err=2; return 0; }
        zfuse_crypto_ctr(&i->crypto,i->nchunk,i->buf,n);
        i->nchunk++;
        i->pos=0; i->end=n;
        return 1;
    }
    if(!ReadFile(i->h,i->buf,(DWORD)i->cap,&got,NULL)||got==0) return 0;
    i->pos=0; i->end=got; return 1;
}
static int in_read(In *i, void *dst, size_t n){
    uint8_t *d=(uint8_t*)dst;
    while(n>0){
        if(i->pos==i->end){ if(!in_fill(i)) return 0; }
        size_t avail=i->end-i->pos;
        size_t take=(n<avail)?n:avail;
        if(d){ memcpy(d,i->buf+i->pos,take); d+=take; }
        i->pos+=take; n-=take;
    }
    return 1;
}
static int in_u16(In *i, uint16_t *v){ return in_read(i,v,2); }
static int in_u32(In *i, uint32_t *v){ return in_read(i,v,4); }
static int in_u64(In *i, uint64_t *v){ return in_read(i,v,8); }

/* 把已验证的相对路径拼到输出根下；非法路径/超长都拒绝 */
static int join_rel(const wchar_t *wout, const char *u8, int L, wchar_t *full){
    wchar_t wrel[PMAX];
    int wn;
    if(L<=0) return 0;
    if(!u8rel_ok((const uint8_t*)u8,(size_t)L)) return 0;
    wn=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,u8,L,wrel,PMAX-1);
    if(wn<=0) return 0;
    wrel[wn]=0;
    if(wcslen(wout)+1+(size_t)wn+1>PMAX) return 0;
    if(_snwprintf(full,PMAX,L"%s\\%s",wout,wrel)<0) return 0;
    return 1;
}

static int unpack(const wchar_t *inPath, const wchar_t *outDir, int force, int mode){
    In in;
    wchar_t wout[PMAX],destp[PMAX],stagep[PMAX];
    int staging=0,existed_empty=0;
    stagep[0]=0; destp[0]=0; wout[0]=0;
    if(!in_open(&in,inPath)){ fprintf(stderr,"cannot open %ls\n",inPath); return 0; }
    {
        uint8_t pre[4]; DWORD rd=0;
        if(ReadFile(in.h,pre,4,&rd,NULL) && rd==4 && memcmp(pre,"PAK2",4)==0){
            uint8_t chdr[ZFUSE_CRYPTO_HDR],pw[ZFUSE_CRYPTO_MAXPW+1];
            size_t got=4; int plen,r;
            memcpy(chdr,pre,4);
            while(got<ZFUSE_CRYPTO_HDR){
                DWORD r2=0;
                if(!ReadFile(in.h,chdr+got,(DWORD)(ZFUSE_CRYPTO_HDR-got),&r2,NULL)||r2==0){
                    fprintf(stderr,"bad encrypted archive\n"); CloseHandle(in.h); return 0;
                }
                got+=r2;
            }
            plen=zfuse_get_password(pw,sizeof(pw)-1,NULL);
            if(plen==0) plen=zfuse_get_password(pw,sizeof(pw)-1,"Password: ");
            if(plen<0){ zfuse_secure_wipe(pw,sizeof(pw)); fprintf(stderr,"password error\n"); CloseHandle(in.h); return 0; }
            if(plen==0){ zfuse_secure_wipe(pw,sizeof(pw)); fprintf(stderr,"password required: set ZFUSE_PASS or run in a console\n"); CloseHandle(in.h); return 0; }
            r=zfuse_crypto_open_header(chdr,(const uint8_t*)"PAK2",pw,(size_t)plen,&in.crypto);
            zfuse_secure_wipe(pw,sizeof(pw));
            if(r==-2){ fprintf(stderr,"wrong password (or archive header corrupted)\n"); CloseHandle(in.h); return 0; }
            if(r!=0){ fprintf(stderr,"bad encrypted archive\n"); CloseHandle(in.h); return 0; }
            in.enc=1; in.cap=OUTBUF; in.buf=(uint8_t*)malloc(in.cap);
        }else{
            LARGE_INTEGER z; z.QuadPart=0;
            SetFilePointerEx(in.h,z,NULL,FILE_BEGIN);
            in.cap=8u<<20; in.buf=(uint8_t*)malloc(in.cap);
        }
        if(!in.buf){ CloseHandle(in.h); fprintf(stderr,"out of memory\n"); return 0; }
    }

    char magic[8]={0};
    if(!in_read(&in,magic,5) || memcmp(magic,MAGIC,5)){
        if(in.err==2) fprintf(stderr,"authentication failed: archive modified or corrupted\n");
        else fprintf(stderr,"bad magic\n");
        CloseHandle(in.h); free(in.buf);
        if(in.enc) zfuse_crypto_wipe(&in.crypto);
        return 0;
    }
    uint32_t nf=0,nd=0;
    if(!in_u32(&in,&nf) || !in_u32(&in,&nd)){
        fprintf(stderr,"truncated\n");
        CloseHandle(in.h); free(in.buf);
        if(in.enc) zfuse_crypto_wipe(&in.crypto);
        return 0;
    }
    if((uint64_t)nf+nd>4000000ull){
        fprintf(stderr,"bad header\n");
        CloseHandle(in.h); free(in.buf);
        if(in.enc) zfuse_crypto_wipe(&in.crypto);
        return 0;
    }

    if(mode==0){
        /* 输出目录预检 + 暂存目录；在确认不动已有内容之前不写任何文件 */
        if(prepare_outdir(outDir,force,wout,destp,&staging,&existed_empty,stagep)!=0){
            CloseHandle(in.h); free(in.buf);
            if(in.enc) zfuse_crypto_wipe(&in.crypto);
            return 0;
        }
        if(!staging) mkdirs(wout);
    }else{
        wcscpy(wout,L".");                 /* test/list：只做路径合法性校验，不落盘 */
    }

    char u8[PMAX*2];
    wchar_t full[PMAX];
    double t0=qnow();
    uint64_t total=0;
    int err=0;

    for(uint32_t i=0;i<nd && !err;i++){
        uint16_t L=0;
        if(!in_u16(&in,&L) || L==0 || L>=sizeof(u8)){ err=1; break; }
        if(!in_read(&in,u8,L)){ err=1; break; }
        if(!join_rel(wout,u8,(int)L,full)){ fprintf(stderr,"bad path in archive\n"); err=1; break; }
        if(mode==0) mkdirs(full);
        else if(mode==2){ u8[L]=0; printf("D\t%s\n",u8); }
    }
    for(uint32_t i=0;i<nf && !err;i++){
        uint16_t L=0; uint64_t sz=0;
        if(!in_u16(&in,&L) || L==0 || L>=sizeof(u8)){ err=1; break; }
        if(!in_read(&in,u8,L)){ err=1; break; }
        if(!in_u64(&in,&sz)){ err=1; break; }
        if(!join_rel(wout,u8,(int)L,full)){ fprintf(stderr,"bad path in archive\n"); err=1; break; }
        if(mode==2){ u8[L]=0; printf("F\t%llu\t%s\n",(unsigned long long)sz,u8); }
        if(mode!=0){
            uint64_t left=sz;
            while(left>0){
                if(in.pos==in.end){ if(!in_fill(&in)){ err=1; break; } }
                size_t avail=in.end-in.pos;
                size_t take=(size_t)((left<avail)?left:avail);
                in.pos+=(size_t)take; left-=take; total+=take;
            }
            continue;
        }
        HANDLE h=CreateFileW(full,GENERIC_WRITE,0,NULL,CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
        if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot create %ls\n",full); err=1; break; }
        uint64_t left=sz;
        while(left>0){
            if(in.pos==in.end){ if(!in_fill(&in)){ err=1; break; } }
            size_t avail=in.end-in.pos;
            DWORD take=(DWORD)((left<avail)?left:avail);
            DWORD wrote=0;
            if(!WriteFile(h,in.buf+in.pos,take,&wrote,NULL)||wrote==0||wrote>take){ err=1; break; }
            in.pos+=wrote; left-=wrote; total+=wrote;
        }
        CloseHandle(h);
    }

    /* 声明条目读完后检查剩余字节：旧版打包器会因预分配留下多余尾部（多为 0）。
     * 解包模式容忍并警告；test 模式按严格验证返回失败；list 模式容忍。 */
    uint64_t trailing=0;
    if(!err){
        for(;;){
            if(in.pos<in.end){ trailing+=(uint64_t)(in.end-in.pos); in.pos=in.end; }
            if(!in_fill(&in)){ if(in.err) err=1; break; }
        }
    }
    if(!err && in.enc && in.err==2){ fprintf(stderr,"authentication failed: archive modified or corrupted\n"); err=1; }
    else if(!err && in.enc && in.err==1) err=1;
    if(!err && mode==1 && trailing>0){
        fprintf(stderr,"strict test failed: %llu extra trailing bytes\n",(unsigned long long)trailing);
        err=1;
    } else if(!err && mode==0 && trailing>0){
        fprintf(stderr,"warning: %llu extra trailing bytes ignored (old packer preallocation?)\n",(unsigned long long)trailing);
    }
    CloseHandle(in.h); free(in.buf);
    if(in.enc) zfuse_crypto_wipe(&in.crypto);

    if(mode==0 && !err && staging){
        if(existed_empty && !RemoveDirectoryW(destp)){
            fprintf(stderr,"cannot replace existing empty output directory\n");
            err=1;
        } else if(!MoveFileExW(stagep,destp,0)){
            fprintf(stderr,"cannot commit output directory (error %lu)\n",(unsigned long)GetLastError());
            err=1;
        }
    }
    if(err){
        if(mode==0 && staging && stagep[0]) rmtree(stagep);
        fprintf(stderr,"ERROR: archive damaged or truncated\n");
        return 0;
    }
    double dt=qnow()-t0;
    if(mode==0){
        printf("restored %u files, %llu bytes\n",nf,(unsigned long long)total);
        printf("time: %.2f s  speed %.0f MB/s\n",dt,dt>0?total/dt/1048576.0:0);
    }else if(mode==1){
        printf("OK: structure verified (%s): %u files, %u dirs, %llu bytes\n",
               in.enc ? "encrypted chunks authenticated by HMAC" : "plaintext: lengths and structure only, no content checksum",
               nf,nd,(unsigned long long)total);
    }else{
        printf("# files=%u dirs=%u bytes=%llu\n",nf,nd,(unsigned long long)total);
    }
    return 1;
}

static int parse_int_w(const wchar_t*s,int*out){
    wchar_t*end=NULL;
    errno=0;
    long v=wcstol(s,&end,10);
    if(end==s || *end!=0 || errno==ERANGE || v<(long)INT_MIN || v>(long)INT_MAX) return 0;
    *out=(int)v;
    return 1;
}

static void usage_pack(void){
    fprintf(stderr,
        "usage:\n"
        "  zfuse-pack c <folder> <out.pak> [-e] [-y]\n"
        "  zfuse-pack d <in.pak> <out-dir> [-y]\n"
        "  zfuse-pack probe <archive>\n"
        "  zfuse-pack test <archive>\n"
        "  zfuse-pack list <archive>\n"
        "  zfuse-pack --version\n"
        "options: -e, --encrypt  type a password (PAK2); ZFUSE_PASS env also enables it\n"
        "         -y, --force    overwrite an existing file / merge into a non-empty folder\n"
        "probe prints PACK1 or PAK2; test verifies the whole archive without writing files.\n");
}

static int run_probe(const wchar_t *wfile){
    HANDLE h=CreateFileW(wfile,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL|FILE_FLAG_SEQUENTIAL_SCAN,NULL);
    if(h==INVALID_HANDLE_VALUE){ fprintf(stderr,"cannot open file\n"); return 1; }
    uint8_t pre[4]; DWORD rd=0;
    if(!ReadFile(h,pre,4,&rd,NULL)||rd<4){ CloseHandle(h); fprintf(stderr,"not a zfuse pack\n"); return 1; }
    if(memcmp(pre,"PAK2",4)==0){
        uint8_t hdr[ZFUSE_CRYPTO_HDR]; size_t got=4; memcpy(hdr,pre,4);
        while(got<ZFUSE_CRYPTO_HDR){
            DWORD r2=0;
            if(!ReadFile(h,hdr+got,(DWORD)(ZFUSE_CRYPTO_HDR-got),&r2,NULL)||r2==0){ CloseHandle(h); fprintf(stderr,"truncated encrypted header\n"); return 1; }
            got+=r2;
        }
        CloseHandle(h);
        if(zfuse_crypto_check_header(hdr,(const uint8_t*)"PAK2")!=0){ fprintf(stderr,"bad encrypted header\n"); return 1; }
        printf("PAK2\n");
        return 0;
    }
    { LARGE_INTEGER z; z.QuadPart=0; SetFilePointerEx(h,z,NULL,FILE_BEGIN); }
    {
        uint8_t m[5]; uint32_t nf=0,nd=0; DWORD r2=0;
        int ok = ReadFile(h,m,5,&r2,NULL) && r2==5 && memcmp(m,"PACK1",5)==0 &&
                 ReadFile(h,&nf,4,&r2,NULL) && r2==4 &&
                 ReadFile(h,&nd,4,&r2,NULL) && r2==4;
        CloseHandle(h);
        if(!ok || (uint64_t)nf+nd>4000000ull){ fprintf(stderr,"not a zfuse pack\n"); return 1; }
        printf("PACK1\n");
        return 0;
    }
}

int main(void){
    int argc=0;
    wchar_t **argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if(!argv){ fprintf(stderr,"cannot read command line\n"); return 1; }
    if(argc>=2 && (wcscmp(argv[1],L"--version")==0 || wcscmp(argv[1],L"-V")==0)){
        printf("zfuse-pack %s\n",ZFUSE_VERSION);
        LocalFree(argv);
        return 0;
    }
    if(argc>=2 && wcscmp(argv[1],L"probe")==0){
        int rc;
        if(argc!=3){ fprintf(stderr,"usage: zfuse-pack probe <archive>\n"); LocalFree(argv); return 1; }
        rc=run_probe(argv[2]);
        LocalFree(argv);
        return rc;
    }
    if(argc>=2 && (wcscmp(argv[1],L"test")==0 || wcscmp(argv[1],L"list")==0)){
        int is_test=(wcscmp(argv[1],L"test")==0);
        const wchar_t *arch=NULL;
        for(int i=2;i<argc;i++){
            const wchar_t*t=argv[i];
            if(!wcscmp(t,L"--threads") || !wcscmp(t,L"-t")){
                if(i+1>=argc){ fprintf(stderr,"missing value for --threads\n"); LocalFree(argv); return 1; }
                int v;
                if(!parse_int_w(argv[++i],&v) || v<1) fprintf(stderr,"warning: bad thread count ignored (zfuse-pack is single-threaded)\n");
                continue;
            }
            if(!arch){ arch=t; continue; }
            fprintf(stderr,"unknown option\n"); LocalFree(argv); return 1;
        }
        if(!arch){ fprintf(stderr,"missing archive path\n"); LocalFree(argv); return 1; }
        int rc=unpack(arch,L".",0,is_test?1:2)?0:1;
        LocalFree(argv);
        return rc;
    }
    int rc=1;
    if(argc < 4 || (wcscmp(argv[1],L"c")!=0 && wcscmp(argv[1],L"d")!=0)){
        if(argc>=2 && wcscmp(argv[1],L"c")!=0 && wcscmp(argv[1],L"d")!=0) fprintf(stderr,"unknown cmd\n");
        usage_pack();
    }else if(wcscmp(argv[1],L"c")==0){
        int want_enc=0,force=0;
        uint8_t pw[ZFUSE_CRYPTO_MAXPW+1];
        int plen;
        for(int i=4;i<argc;i++){
            if(wcscmp(argv[i],L"-e")==0 || wcscmp(argv[i],L"--encrypt")==0){ want_enc=1; continue; }
            if(wcscmp(argv[i],L"-y")==0 || wcscmp(argv[i],L"--force")==0 || wcscmp(argv[i],L"--overwrite")==0){ force=1; continue; }
            fprintf(stderr,"unknown option\n");
            LocalFree(argv);
            return 1;
        }
        plen=zfuse_get_password(pw,sizeof(pw)-1,NULL);
        if(plen==0 && want_enc){
            plen=zfuse_get_password(pw,sizeof(pw)-1,"Password: ");
            if(plen>0){
                uint8_t pw2[ZFUSE_CRYPTO_MAXPW+1];
                int l2=zfuse_get_password(pw2,sizeof(pw2)-1,"Repeat password: ");
                if(l2!=plen || memcmp(pw,pw2,(size_t)plen)!=0){
                    zfuse_secure_wipe(pw,sizeof(pw)); zfuse_secure_wipe(pw2,sizeof(pw2));
                    fprintf(stderr,"passwords do not match\n");
                    LocalFree(argv);
                    return 1;
                }
                zfuse_secure_wipe(pw2,sizeof(pw2));
            } else if(plen==0){
                fprintf(stderr,"password required: set ZFUSE_PASS or run in a console\n");
                LocalFree(argv);
                return 1;
            }
        }
        if(plen<0){ zfuse_secure_wipe(pw,sizeof(pw)); fprintf(stderr,"password error\n"); LocalFree(argv); return 1; }
        rc = pack(argv[2],argv[3],plen>0?pw:NULL,(size_t)(plen>0?plen:0),zfuse_kdf_default_iters(),force) ? 0 : 1;
        zfuse_secure_wipe(pw,sizeof(pw));
    }else if(wcscmp(argv[1],L"d")==0){
        int force=0;
        for(int i=4;i<argc;i++){
            if(wcscmp(argv[i],L"-y")==0 || wcscmp(argv[i],L"--force")==0 || wcscmp(argv[i],L"--overwrite")==0){ force=1; continue; }
            fprintf(stderr,"unknown option\n");
            LocalFree(argv);
            return 1;
        }
        rc = unpack(argv[2],argv[3],force,0) ? 0 : 1;
    }
    LocalFree(argv);
    return rc;
}
