// 常驻首刷监督器只负责选择应用、转发停止信号及看护一次试启动。
// 业务进程退出并清理媒体以后才能切换，禁止从下载线程直接重启设备。
#include "ota.h"
#include "trust.h"
#include <fcntl.h>
#include <mbedtls/sha256.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define CUBEE_MAGIC 0x31435049u
// 信号处理器不触碰文件或任务记录。
static volatile sig_atomic_t cubee_quit;
static void cubee_quitting(int sig)
{
    cubee_quit=sig;
}

// 从本机配置定位应用卷，路径长度为后续固定文件名预留空间。
static bool cubee_location(struct cubee_ota *a, const struct cubee_config *cfg)
{
    const char *path=cfg->media.executable, *base=strrchr(path,'/');
    if (!base || path[0]!='/' || strcmp(base,"/cubee-media") || strlen(path)>4000) return false;
    snprintf(a->root,sizeof(a->root),"%.*s",(int)(base-path),path);
    a->cfg=cfg;
    return true;
}

// 记录用一个事务提交，避免断电后出现程序、媒体、清单来自不同版本。
// 正常终态保留最后一次接单身份，初装时不存在记录才允许使用底包。
int cubee_ota_read(struct cubee_ota *a)
{
    char path[4200];
    snprintf(path,sizeof(path),"%s/.ota-state",a->root);
    FILE *f=fopen(path,"rb");
    struct cubee_ota_record *s=&a->state;
    if (!f) {
        if (errno!=ENOENT) return -errno;
        *s=(struct cubee_ota_record){.stage=CUBEE_DONE,.active=CUBEE_BASE};
        return 0;
    }
    // 先检查整个结构及其摘要，再解释索引和阶段。
    unsigned char digest[32];
    bool ok=fread(s,1,sizeof(*s),f)==sizeof(*s) && fgetc(f)==EOF && !ferror(f);
    if (fclose(f) || !ok || s->magic!=CUBEE_MAGIC || s->active>CUBEE_BASE || s->stage>CUBEE_DONE ||
        mbedtls_sha256((unsigned char *)s,offsetof(struct cubee_ota_record,checksum),digest,0) ||
        memcmp(digest,s->checksum,32)) return -EBADMSG;
    return 0;
}

// 进度编号和报告时间在入队时冻结，网络重连直接重发同一份业务事件。
int cubee_ota_save(struct cubee_ota *a, unsigned stage)
{
    struct cubee_ota_record *s=&a->state;
    s->magic=CUBEE_MAGIC;
    s->stage=stage;
    if (stage>=CUBEE_DOWNLOAD && stage<=CUBEE_RESTORED) {
        s->seq++;
        s->reported=time(NULL);
    }
    if (mbedtls_sha256((unsigned char *)s,offsetof(struct cubee_ota_record,checksum),s->checksum,0))
        return -EIO;
    int dir=open(a->root,O_DIRECTORY|O_CLOEXEC|O_RDONLY);
    if (dir<0) return -errno;
    // 原子替换前刷文件，替换后刷目录。任何错误都不允许继续推进业务阶段。
    int fd=openat(dir,".ota-next",O_CREAT|O_NOFOLLOW|O_TRUNC|O_WRONLY|O_CLOEXEC,0600);
    int rc=-EIO;
    if (fd>=0) {
        bool ok=write(fd,s,sizeof(*s))==sizeof(*s) && !fsync(fd);
        if (!close(fd) && ok && !renameat(dir,".ota-next",dir,".ota-state") && !fsync(dir)) rc=0;
    }
    if (close(dir)) rc=-EIO;
    return rc;
}

// 子进程在原始配置的基础上只替换两条安装路径。
// 同机设备身份、控制日志、隐私设置及 CA 均不进入应用包。
static int cubee_child(struct cubee_config *cfg, struct cubee_ota *a, unsigned slot)
{
    char media[4200],inventory[4200];
    if (slot!=CUBEE_BASE) {
        snprintf(media,sizeof(media),"%s/.ota%u/cubee-media",a->root,slot);
        snprintf(inventory,sizeof(inventory),"%s/.ota%u/inventory",a->root,slot);
        cfg->media.executable=media;
        cfg->installed_inventory_file=inventory;
    }
    return cubee_control_run(cfg);
}

// 父进程保持 runit 跟踪的原 PID。子进程不继承上一版的媒体句柄和网络状态。
// 若父进程意外死亡，内核终止子进程，避免下次启动出现两个相同身份。
static int cubee_spawn(struct cubee_ota *a, char **argv, unsigned slot, bool trial)
{
    pid_t parent=getpid(), pid=fork();
    if (pid<0) return -errno;
    if (!pid) {
        char file[4200], index[12];
        snprintf(index,sizeof(index),"%u",slot);
        if (slot==CUBEE_BASE) snprintf(file,sizeof(file),"%s/cubee-ipc",a->root);
        else snprintf(file,sizeof(file),"%s/.ota%u/cubee-ipc",a->root,slot);
        if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent ||
            setenv("CUBEE_MAIN_ROOT",a->root,1) || setenv("CUBEE_MAIN_SLOT",index,1)) _exit(126);
        execv(file,argv);
        _exit(127);
    }
    int status;
    int64_t end=cubee_monotonic_ms()+90000;
    bool stopping=false;
    for (;;) {
        // 正常运行时阻塞等待。仅试运行和受控退出需要有界轮询。
        pid_t got=waitpid(pid,&status,(trial || stopping || cubee_quit)?WNOHANG:0);
        if (got==pid) return WIFEXITED(status) && WEXITSTATUS(status)==0 ? 0 : -ECHILD;
        if (got<0 && errno!=EINTR) return -errno;
        int64_t now=cubee_monotonic_ms();
        if (trial && !stopping) {
            // 业务进程完成配置握手并提交新槽后解除看护。
            if (!cubee_ota_read(a) && a->state.stage!=CUBEE_TRIAL) trial=false;
        }
        if (!stopping && (cubee_quit || (trial && now>=end))) {
            if (kill(pid,SIGTERM) && errno!=ESRCH) return -errno;
            stopping=true;
            end=now+12000;
        } else if (stopping && now>=end && kill(pid,SIGKILL) && errno!=ESRCH) return -errno;
        usleep(200000);
    }
}

// 只有已获 REBOOTING 确认的任务可以试启动一次。
// 在试运行期间掉电或崩溃时，下一轮必定恢复最后一次已确认的槽。
int cubee_ota_run(struct cubee_config *cfg, char **argv)
{
    struct cubee_ota a={0};
    if (!cubee_location(&a,cfg)) return cubee_control_run(cfg);
    const char *slot=getenv("CUBEE_MAIN_SLOT");
    if (slot) {
        if (strlen(slot)!=1 || !strchr("012",*slot)) return -EINVAL;
        return cubee_child(cfg,&a,(unsigned)(*slot-'0'));
    }
    // 服务 PID 始终对应首刷的监督进程，业务子进程仍沿用 cubee-ipc 名称。
    if (prctl(PR_SET_NAME,"cubee-launch")) return -errno;
    struct sigaction action={.sa_handler=cubee_quitting};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM,&action,NULL) || sigaction(SIGINT,&action,NULL)) return -errno;
    for (;;) {
        if (cubee_ota_read(&a)) return -EIO;
        unsigned active=a.state.active;
        bool trial=a.state.stage==CUBEE_ARMED;
        if (trial) {
            // 必须先记下试启动，再执行新文件，防止故障版本无限重启。
            active=cubee_candidate(active);
            if (cubee_ota_save(&a,CUBEE_TRIAL)) return -EIO;
        } else if (a.state.stage==CUBEE_TRIAL) {
            strcpy(a.state.error,"STARTUP_FAILED");
            if (cubee_ota_save(&a,CUBEE_REVERT)) return -EIO;
        }
        if (cubee_quit) return 0;
        int rc=cubee_spawn(&a,argv,active,trial);
        if (cubee_quit) return 0;
        if (cubee_ota_read(&a)) return -EIO;
        if (a.state.stage!=CUBEE_ARMED && a.state.stage!=CUBEE_TRIAL) return rc;
    }
}

// 启动时读取实际安装清单，禁止把编译机版本当作设备的升级基线。
int cubee_ota_open(struct cubee_runtime *r)
{
    const char *slot=getenv("CUBEE_MAIN_SLOT");
    if (!slot) return 0;
    struct cubee_ota *a=r->ota=calloc(1,sizeof(*a));
    if (!a) return -ENOMEM;
    atomic_init(&a->cancel,false);
    atomic_init(&a->result,0);
    // 子进程配置的媒体路径可能已指向新槽，根目录始终来自最初的启动入口。
    const char *root=getenv("CUBEE_MAIN_ROOT");
    if (!root || strlen(root)>4000) return -EINVAL;
    strcpy(a->root,root);
    a->cfg=r->cfg;
    int rc=cubee_ota_read(a);
    if (rc) return rc;
    struct cubee_ota_record *s=&a->state;
    unsigned expected=s->stage==CUBEE_TRIAL ? cubee_candidate(s->active) : s->active;
    if (expected!=(unsigned)(*slot-'0')) return -EINVAL;
    yyjson_doc *doc=NULL;
    rc=cubee_json_load(r->cfg->installed_inventory_file,16384,&doc);
    if (rc) return rc;
    // 此产品只有一个 MAIN，保留独立设备身份卷，不能丢弃未识别的安装模块。
    yyjson_val *v=yyjson_doc_get_root(doc), *mods=yyjson_obj_get(v,"modules");
    yyjson_val *hw=yyjson_obj_get(v,"hardware"), *m=yyjson_arr_get_first(mods);
    const char *version=cubee_text(m,"version",31), *hash=cubee_optional(m,"sha256",64);
    if (yyjson_arr_size(mods)!=1 || !yyjson_equals_str(yyjson_obj_get(hw,"model"),CUBEE_MODEL) ||
        !yyjson_equals_str(yyjson_obj_get(m,"moduleCode"),"MAIN") || !version || strcmp(version,CUBEE_BUILD_VERSION) || !hash) rc=-EINVAL;
    else {
        strcpy(a->version,version);
        strcpy(a->installed,hash);
        if (s->stage==CUBEE_TRIAL && (strcmp(version,s->target) || strcmp(hash,s->hash))) rc=-EINVAL;
        if (s->stage==CUBEE_REVERT && strcmp(version,s->source)) rc=-EINVAL;
    }
    yyjson_doc_free(doc);
    if (rc) return rc;
    // 进程丢失后不保存或重造临时 URL；先补发已持久化阶段，再报告中断。
    return 0;
}
