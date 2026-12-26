// 在独立目录验证持久化、包边界和恢复。测试包没有平台签名，不能用于线上升级。
#define _GNU_SOURCE
#include "ota/ota.h"
#include <assert.h>
#include <fcntl.h>
#include <mbedtls/sha256.h>
#include <unistd.h>

// 仅构造已验证签名后的本地输入，两个 ELF 头均不具备可执行内容。
// 分别校验短读、重算摘要和检查版本的一致性。
static void cubee_package(struct cubee_ota *a)
{
    unsigned char body[176]="CBIPC01";
    memcpy(body+8,"1.2.3",5);
    body[40]=body[44]=64;
    for (unsigned i=48;i<sizeof(body);i+=64) {
        memcpy(body+i,"\177ELF\1\1",6);
        body[i+16]=2;
        body[i+18]=40;
    }
    struct cubee_ota_record *s=&a->state;
    strcpy(s->target,"1.2.3");
    s->bytes=sizeof(body);
    unsigned char digest[32];
    assert(!mbedtls_sha256(body,sizeof(body),digest,0));
    cubee_ota_hex(digest,s->hash);
    s->stage=CUBEE_OTA_VERIFY;
    // 第一次少一个字节，第二次只破坏内容，第三次和第四次检查版本和正确输入。
    for (unsigned i=0;i<4;i++) {
        int fd=open(".ota-package",O_WRONLY|O_TRUNC|O_CREAT,0600);
        assert(fd>=0);
        body[175]=i==1;
        s->target[4]=i==2?'4':'3';
        ssize_t size=(ssize_t)sizeof(body)-(i==0);
        assert(write(fd,body,(size_t)size)==size && !close(fd));
        cubee_ota_worker(a);
        assert(atomic_load(&a->result)==(i==3?1:-1));
    }
    // 写入只能发生在非活动槽，成功后移除暂存文件。
    s->stage=CUBEE_INSTALL;
    cubee_ota_worker(a);
    assert(atomic_load(&a->result)==1 && access(".ota-package",F_OK));
    assert(!access(".ota0/cubee-ipc",X_OK) && !access(".ota0/cubee-media",X_OK));
    struct cubee_inventory *inv=NULL;
    assert(!cubee_inventory_load(".ota0/inventory",&inv));
    cubee_inventory_free(&inv);
    assert(!unlink(".ota0/cubee-ipc") && !unlink(".ota0/cubee-media"));
    assert(!unlink(".ota0/inventory") && !rmdir(".ota0"));
}

// 不依赖本机安装配置。验证断电重读不会抢先切换活动槽或重置报告序号。
int main(void)
{
    char tmp[]="/tmp/cubee-ota-XXXXXX";
    int root=open(".",O_DIRECTORY|O_RDONLY);
    assert(root>=0 && mkdtemp(tmp) && !chdir(tmp));
    struct cubee_ota a={.root="."}, b={.root="."};
    assert(!cubee_ota_read(&a) && a.state.active==CUBEE_BASE);
    assert(cubee_candidate(CUBEE_BASE)==0 && cubee_candidate(0)==1 && cubee_candidate(1)==0);
    cubee_package(&a);
    // 只有生成实际报告的阶段占用事件序号，内部阶段不产生虚假事件。
    assert(!cubee_ota_save(&a,CUBEE_REBOOT) && a.state.seq==1);
    assert(!cubee_ota_save(&a,CUBEE_TRIAL));
    assert(!cubee_ota_read(&b) && b.state.active==CUBEE_BASE && b.state.seq==1);
    assert(!cubee_ota_save(&b,CUBEE_REVERT) && b.state.seq==2);
    // 损坏的记录不能当成首刷，更不能执行损坏的候选索引。
    int fd=open(".ota-state",O_WRONLY);
    assert(fd>=0 && pwrite(fd,"X",1,15)==1 && !close(fd));
    assert(cubee_ota_read(&b)==-EBADMSG);
    assert(!unlink(".ota-state") && !fchdir(root) && !close(root) && !rmdir(tmp));
    // 内核给两次应用启动分别签发不同 UUID，同次启动的重报只借用已读内容。
    struct cubee_boot first,second;
    assert(!cubee_boot_read("/proc/sys/kernel/random/uuid","/sys/class/watchdog",&first));
    assert(!cubee_boot_read("/proc/sys/kernel/random/uuid","/sys/class/watchdog",&second));
    assert(strcmp(first.id,second.id));
    return 0;
}
