/* Compiled by test_bmc_migrate.py, which injects the two partition binaries.
 * A reset discards RAM, an uncommitted NVS value and the flash driver state. */
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EPASS_LAYOUT_MIGRATOR 1
#define BMC_BRIDGE_TAG "EPN-MIG2"
#define BMC_LEGACY_SLOT_BYTES 0x180000u
#define BMC_LARGE_SLOT_BYTES 0x1e0000u
#define BOOT_LOGO_MAX 65536u
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_INVALID_STATE (-2)
#define ESP_ERR_NO_MEM (-3)
#define ESP_ERR_NVS_NOT_FOUND (-4)
#define ESP_ERR_INVALID_CRC (-5)
#define ESP_PARTITION_TYPE_PARTITION_TABLE 3
#define ESP_PARTITION_SUBTYPE_PARTITION_TABLE_PRIMARY 0
#define ESP_MAC_BT 1
#define ESP_IMAGE_VERIFY 1
#define OTA_WITH_SEQUENTIAL_WRITES ((size_t)-1)
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define BMC_PIN_APP_RESET 7
#define GPIO_MODE_OUTPUT_OD 3
#define PSA_HASH_OPERATION_INIT {0}
#define PSA_ALG_SHA_256 1
#define PSA_SUCCESS 0
#define EFUSE_RD_REPEAT_DATA0_REG 0
#define EFUSE_RD_REPEAT_DATA3_REG 1
#define EFUSE_DIS_FORCE_DOWNLOAD 2
#define EFUSE_DIS_DOWNLOAD_MODE 4
#define REG_READ(n) fuses[n]
#define pdMS_TO_TICKS(n) (n)

typedef int esp_err_t;
typedef int nvs_handle_t;
typedef unsigned esp_ota_handle_t;
typedef struct { uint32_t address, size; } esp_partition_t;
typedef struct { uint32_t image_len; } esp_image_metadata_t;
typedef struct { uint32_t offset, size; } esp_partition_pos_t;
typedef struct { uint8_t app_elf_sha256[32]; } esp_app_desc_t;
typedef struct { size_t count; unsigned mask; } psa_hash_operation_t;
static uint32_t fuses[2];
static unsigned char flash[0x400000], original[0x400000], app[BMC_LEGACY_SLOT_BYTES];
static uint8_t workspace[8192], saved_logo[4096 + BOOT_LOGO_MAX];
static void *esp_flash_default_chip = flash;
static esp_app_desc_t desc;
static esp_partition_t running, boot;
static uint32_t img_len, selected, logo_size, logo_addr, chip_size;
static bool power_ok, synced, logo_ok, pass_frozen, logo_frozen, guarded, rtc_reset;
static unsigned event, cut, writes, restore_calls, guard_calls, marked;
static jmp_buf reset;
enum { REBOOT=1, POWER_LOST, WEB_REQUIRED, DONE, STOPPED };
enum fault {
    NONE, BAD_HASH, BAD_MAC, BAD_NVS, BAD_COMMIT, BAD_VERIFY, BAD_OLD_COPY,
    BAD_NEW_COPY, BAD_LENGTH, BAD_SELECT, BAD_READBACK, BAD_WRITE, BAD_REGISTER,
    BAD_BEGIN, BAD_TABLE, BAD_END, BAD_GUARD, LOST_POWER, BAD_CLEAR, LOST_RECEIPT
};
static enum fault fault;

static void point(void)
{
    if (++event == cut) longjmp(reset, POWER_LOST);
}

static void *buffer_alloc(size_t size) { assert(size == sizeof(workspace)); return workspace; }
static void buffer_free(void *p) { assert(p == workspace); }
static void esp_restart(void) { longjmp(reset, REBOOT); }
static void bmc_recovery_mark_bmc_alive(void) { marked++; }
static void vTaskDelay(unsigned ticks) { assert(ticks); }
static int esp_task_wdt_reset(void) { return ESP_OK; }
static int gpio_set_level(int pin, int high) { assert(pin == BMC_PIN_APP_RESET && !high); return ESP_OK; }
static int gpio_set_direction(int pin, int mode)
{
    assert(pin == BMC_PIN_APP_RESET && mode == GPIO_MODE_OUTPUT_OD);
    return ESP_OK;
}
static unsigned settling;
static bool charger_attached = true;
static int bq25601_init(void) { charger_attached=true; return ESP_OK; }
static int Bq25601ReadExternalPower(bool *p)
{
    if (!charger_attached) return ESP_ERR_INVALID_STATE;
    *p=power_ok && !settling;
    if (settling) settling--;
    return ESP_OK;
}
static int esp_read_mac(uint8_t *mac, int type)
{
    assert(type == ESP_MAC_BT);
    for (int i=0; i<6; ++i) mac[i] = (uint8_t)(i+1);
    if (fault == BAD_MAC) mac[5]++;
    return ESP_OK;
}
static bool bmc_pass_migration_freeze(void) { return pass_frozen = synced; }
static void bmc_pass_migration_release(void) { pass_frozen = false; }
static void bmc_pass_migration_reset_rtc(void) { rtc_reset = true; }
static int boot_logo_freeze(uint32_t *address, uint32_t *length)
{
    *address = logo_addr;
    *length = logo_size;
    logo_frozen=logo_ok;
    return logo_ok ? ESP_OK : ESP_ERR_INVALID_CRC;
}
static void boot_logo_unfreeze(void) { logo_frozen=false; }
static const esp_partition_t *esp_ota_get_running_partition(void) { return &running; }
static const esp_partition_t *esp_ota_get_boot_partition(void) { return &boot; }
static const esp_app_desc_t *esp_app_get_description(void) { return &desc; }
static int esp_flash_get_size(void *chip,uint32_t *size) { assert(!chip); *size=chip_size; return ESP_OK; }
static unsigned bmc_layout_id(void);
static const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *p);
static int esp_ota_set_boot_partition(const esp_partition_t *p);
static int esp_flash_read(void *,void *,uint32_t,size_t);
static int esp_flash_write(void *,const void *,uint32_t,size_t);
static int esp_flash_erase_region(void *,uint32_t,size_t);
static int esp_image_verify(int,const esp_partition_pos_t *,esp_image_metadata_t *);
static int esp_partition_register_external(void *,uint32_t,size_t,const char *,int,int,const esp_partition_t **);
static int esp_ota_begin(const esp_partition_t *,size_t,esp_ota_handle_t *);
static int esp_ota_write(esp_ota_handle_t,const void *,size_t);
static int esp_ota_end(esp_ota_handle_t);
static int esp_ota_abort(esp_ota_handle_t);
static int esp_flash_set_dangerous_write_protection(void *,bool);
static int nvs_open(const char *,int,nvs_handle_t *);
static int nvs_get_blob(nvs_handle_t,const char *,void *,size_t *);
static int nvs_set_blob(nvs_handle_t,const char *,const void *,size_t);
static int nvs_commit(nvs_handle_t);
static int nvs_erase_key(nvs_handle_t,const char *);
static void nvs_close(nvs_handle_t);
static int psa_crypto_init(void) { return PSA_SUCCESS; }
static int psa_hash_setup(psa_hash_operation_t *op, int alg)
{
    assert(alg == PSA_ALG_SHA_256);
    op->mask=7;
    return PSA_SUCCESS;
}
static int psa_hash_update(psa_hash_operation_t *,const uint8_t *,size_t);
static int psa_hash_finish(psa_hash_operation_t *,uint8_t *,size_t,size_t *);
static int psa_hash_abort(psa_hash_operation_t *op) { (void)op; return PSA_SUCCESS; }
static uint32_t esp_rom_crc32_le(uint32_t crc,const uint8_t *bytes,size_t size)
{
    crc=~crc;
    while (size--) {
        crc ^= *bytes++;
        for (int bit=0; bit<8; bit++) crc=(crc>>1) ^ ((crc&1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

#define malloc buffer_alloc
#define free buffer_free
#include "bmc_migrate.c"
#undef malloc
#undef free

static move_plan_t plan, pending;
static bool have_plan, dirty, deleting;

/* Python checks the two table digests. Here the fake PSA stream compares
 * every byte, including the synthetic loader, before returning its tag. */
static int psa_hash_update(psa_hash_operation_t *op,const uint8_t *src,size_t n)
{
    size_t i=op->count;
    if (i+n>14752 || memcmp(src,original+i,n)) op->mask &= ~1u;
    if (i+n>TABLE_LEN || memcmp(src,old_bytes+i,n)) op->mask &= ~2u;
    if (i+n>TABLE_LEN || memcmp(src,new_bytes+i,n)) op->mask &= ~4u;
    op->count+=n;
    return PSA_SUCCESS;
}
static int psa_hash_finish(psa_hash_operation_t *op,uint8_t *sum,size_t size,size_t *len)
{
    assert(size==32);
    const char *tag=op->mask==1 && op->count==14752 ? old_loader :
                    op->mask==2 && op->count==TABLE_LEN ? old_table :
                    op->mask==4 && op->count==TABLE_LEN ? new_table : NULL;
    if (!tag || fault==BAD_HASH) return ESP_FAIL;
    for (size_t i=0; i<size; ++i) assert(sscanf(tag+2*i,"%2hhx",&sum[i])==1);
    *len=size;
    return PSA_SUCCESS;
}

static int nvs_open(const char *name,int mode,nvs_handle_t *handle)
{
    assert(!strcmp(name,"layout"));
    *handle=mode;
    return fault==BAD_NVS ? ESP_FAIL : ESP_OK;
}
static int nvs_get_blob(nvs_handle_t h,const char *key,void *data,size_t *len)
{
    (void)h;
    assert(!strcmp(key,PLAN_KEY));
    if (!have_plan) return ESP_ERR_NVS_NOT_FOUND;
    if (h==NVS_READWRITE && data && fault==LOST_RECEIPT) return ESP_FAIL;
    if (data) {
        assert(*len>=sizeof(plan));
        memcpy(data,&plan,sizeof(plan));
    }
    *len=sizeof(plan);
    return ESP_OK;
}
static int nvs_set_blob(nvs_handle_t h,const char *key,const void *data,size_t len)
{
    assert(h==NVS_READWRITE && !strcmp(key,PLAN_KEY) && len==sizeof(pending));
    memcpy(&pending,data,len);
    dirty=true;
    deleting=false;
    return ESP_OK;
}
static int nvs_erase_key(nvs_handle_t h,const char *key)
{
    assert(h==NVS_READWRITE && !strcmp(key,PLAN_KEY) && have_plan && plan.phase==RESTORED);
    if (fault==BAD_CLEAR) return ESP_FAIL;
    dirty=deleting=true;
    return ESP_OK;
}
static int nvs_commit(nvs_handle_t h)
{
    assert(h==NVS_READWRITE && dirty);
    if (fault==BAD_COMMIT) return ESP_FAIL;
    point();
    if (!deleting) plan=pending;
    have_plan=!deleting;
    dirty=false;
    point();
    return ESP_OK;
}
static void nvs_close(nvs_handle_t h) { (void)h; dirty=false; }

static unsigned bmc_layout_id(void)
{
    if (!memcmp(flash+TABLE,old_bytes,TABLE_LEN)) return 1;
    if (!memcmp(flash+TABLE,new_bytes,TABLE_LEN)) return 2;
    return 0;
}
static const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *p)
{
    static const esp_partition_t dest={OLD0,BMC_LEGACY_SLOT_BYTES};
    assert(!p && running.address==OLD1);
    return &dest;
}
static int esp_ota_set_boot_partition(const esp_partition_t *p)
{
    assert(p->address==OLD0 && !memcmp(flash+OLD0,app,img_len));
    if (fault==BAD_SELECT) return ESP_FAIL;
    point();
    selected=0;
    point();
    return ESP_OK;
}
static int esp_image_verify(int mode,const esp_partition_pos_t *p,esp_image_metadata_t *out)
{
    assert(mode==ESP_IMAGE_VERIFY && p->size>=img_len && p->offset+img_len<=sizeof(flash));
    if (fault==BAD_VERIFY || (fault==BAD_OLD_COPY && p->offset==OLD0) ||
        (fault==BAD_NEW_COPY && p->offset==NEW0) || memcmp(flash+p->offset,app,img_len)) return ESP_FAIL;
    out->image_len=fault==BAD_LENGTH ? 295 : img_len;
    if (fault==LOST_POWER && p->offset==NEW0) power_ok=false;
    return ESP_OK;
}

static int esp_flash_read(void *chip,void *out,uint32_t offset,size_t n)
{
    assert(!chip && n && offset+n<=sizeof(flash));
    memcpy(out,flash+offset,n);
    if (fault==BAD_READBACK && offset==NEW0 && n==SECTOR) ((uint8_t *)out)[0]^=1;
    return ESP_OK;
}

static void check_destination(uint32_t start,size_t size)
{
    assert(guarded && start>=NEW_STORAGE && start+size<=0x3a0000 && start%SECTOR==0);
    assert(start+size<=running.address || start>=running.address+running.size);
    if (running.address==OLD1) {
        assert(start>=OLD0 && start+size<=OLD1 && plan.phase==REQUESTED);
    } else if (running.address==OLD0) {
        if (start>=NEW0) assert(plan.phase==SNAPSHOT_READY);
        else assert(start>=SCRATCH && start+size<=SCRATCH+sizeof(saved_logo) && plan.phase==REQUESTED);
    } else {
        assert(running.address==NEW0 && bmc_layout_id()==2);
        if (start>=NEW1) {
            assert(plan.phase==RESTORED);
            assert((start==NEW1 && size<=SECTOR) ||
                   (start>=SCRATCH && start+size<=SCRATCH+sizeof(saved_logo)));
        } else assert(plan.phase==SNAPSHOT_READY && start+size<=NEW1);
    }
}

static int esp_flash_erase_region(void *chip,uint32_t offset,size_t n)
{
    assert(!chip && n && !(n%SECTOR));
    check_destination(offset,n);
    if (offset==NEW_STORAGE) restore_calls++;
    writes++;
    for (size_t i=0; i<n; i+=SECTOR) {
        memset(flash+offset+i,0xff,SECTOR/2);
        point();
        memset(flash+offset+i+SECTOR/2,0xff,SECTOR/2);
        point();
    }
    return ESP_OK;
}

static int esp_flash_write(void *chip,const void *src,uint32_t offset,size_t n)
{
    assert(!chip && n && n<=SECTOR);
    check_destination(offset,n);
    writes++;
    for (size_t i=0; i<n; ++i) {
        assert(flash[offset+i]==0xff);
        flash[offset+i]&=((const uint8_t *)src)[i];
        if (i==n/2) point();
    }
    point();
    return fault==BAD_WRITE ? ESP_FAIL : ESP_OK;
}

static const esp_partition_t primary={TABLE,SECTOR};
static int esp_partition_register_external(void *chip,uint32_t address,size_t n,const char *name,
                                            int type,int sub,const esp_partition_t **out)
{
    assert(!chip && address==TABLE && n==SECTOR && !strcmp(name,"layout"));
    assert(type==ESP_PARTITION_TYPE_PARTITION_TABLE && sub==ESP_PARTITION_SUBTYPE_PARTITION_TABLE_PRIMARY);
    assert(!selected && running.address==OLD0 && plan.phase==SNAPSHOT_READY);
    assert(!memcmp(flash+NEW0,app,img_len));
    if (logo_size) assert(!memcmp(flash+SCRATCH,saved_logo,SECTOR+logo_size));
    *out=&primary;
    return fault==BAD_REGISTER ? ESP_FAIL : ESP_OK;
}

static int esp_ota_begin(const esp_partition_t *p,size_t size,esp_ota_handle_t *handle)
{
    assert(p==&primary && size==OTA_WITH_SEQUENTIAL_WRITES && guarded && power_ok);
    if (fault==BAD_BEGIN) return ESP_FAIL;
    guarded=false;
    *handle=1;
    return ESP_OK;
}

static int esp_ota_write(esp_ota_handle_t h,const void *data,size_t size)
{
    assert(h==1 && !guarded && size==TABLE_LEN && !memcmp(data,new_bytes,size));
    writes++;
    /* A valid app at NEW0 cannot help when there is no readable table. */
    memset(flash+TABLE,0xff,SECTOR);
    point();
    memcpy(flash+TABLE,data,48);
    point();
    if (fault==BAD_TABLE) return ESP_FAIL;
    memcpy(flash+TABLE,data,8*32+16);
    point();
    memcpy(flash+TABLE,data,size);
    point();
    return ESP_OK;
}
static int esp_ota_end(esp_ota_handle_t h)
{
    assert(h==1 && !guarded && bmc_layout_id()==2);
    return fault==BAD_END ? ESP_FAIL : ESP_OK;
}
static int esp_ota_abort(esp_ota_handle_t h) { assert(h==1 && !guarded); return ESP_OK; }
static int esp_flash_set_dangerous_write_protection(void *chip,bool enable)
{
    assert(chip==flash && enable);
    guard_calls++;
    if (fault==BAD_GUARD) return ESP_FAIL;
    guarded=true;
    return ESP_OK;
}

static unsigned web_repairs;
static void startup(void)
{
    dirty=deleting=logo_frozen=pass_frozen=false;
    guarded=true;
    atomic_store(&restarting,false);
    unsigned layout=bmc_layout_id();
    assert(layout==1 || layout==2);
    running=boot=(esp_partition_t){
        layout==1 ? (selected ? OLD1 : OLD0) : (selected ? NEW1 : NEW0),
        layout==1 ? BMC_LEGACY_SLOT_BYTES : BMC_LARGE_SLOT_BYTES
    };
    assert(!memcmp(flash+running.address,app,img_len));
}

static void prepare(unsigned slot,unsigned bank,size_t logo,size_t len)
{
    assert(logo<=BOOT_LOGO_MAX && bank<=1 && slot<=1);
    memset(original,0x5a,sizeof(original));
    memset(original+TABLE,0xff,SECTOR);
    memcpy(original+TABLE,old_bytes,TABLE_LEN);
    for (size_t i=0; i<len; i++) app[i]=(uint8_t)(31*i+i/113+17);
    app[0]=0xe9;
    memcpy(app+288,BMC_BRIDGE_TAG,8);
    memcpy(original+(slot ? OLD1 : OLD0),app,len);
    for (unsigned i=0; i<2; ++i) {
        uint8_t *p=original+0x320000u+i*0x40000u;
        memset(p,0xff,sizeof(saved_logo));
        if (!logo) continue;
        for (size_t j=0; j<logo; j++) p[SECTOR+j]=(uint8_t)(j*67+i*5);
        uint32_t words[18]={0x314c3843u,i==bank?12:11,(uint32_t)logo,
                            esp_rom_crc32_le(0,p+SECTOR,logo)};
        words[17]=esp_rom_crc32_le(0,(uint8_t *)words,68);
        memcpy(p,words,sizeof(words));
    }
    logo_addr=0x320000u+bank*0x40000u;
    logo_size=logo;
    img_len=len;
    selected=slot;
    memcpy(saved_logo,original+logo_addr,sizeof(saved_logo));
    memset(desc.app_elf_sha256,0x63,32);
    chip_size=sizeof(flash);
}

static void reset_case(unsigned point_index)
{
    memcpy(flash,original,sizeof(flash));
    selected=!memcmp(original+OLD1,app,img_len);
    event=writes=guard_calls=marked=restore_calls=web_repairs=0;
    cut=point_index;
    have_plan=rtc_reset=false;
    synced=logo_ok=power_ok=true;
    fuses[0]=fuses[1]=0;
    fault=NONE;
    startup();
}

static int request(void)
{
    int cause=setjmp(reset);
    if (cause) return cause;
    assert(!strcmp(bmc_migration_request("010203040506"),"restarting"));
    assert(pass_frozen && logo_frozen);
    bmc_migration_poll();
    abort();
}

static bool rescue;
static void bmc_recovery_request_rescue(void) { rescue=true; }
static int debug_init(void)
{
    /* boot path */
    return ESP_OK;
}

static int resume(void)
{
    if (!bmc_layout_id()) return WEB_REQUIRED;
    startup();
    int cause=setjmp(reset);
    if (cause) return cause;
    rescue=false;
    int rc=debug_init();
    assert(rescue==(rc!=ESP_OK));
    return rc==ESP_OK ? DONE : STOPPED;
}

static void recover_table(void)
{
    assert(plan.phase==SNAPSHOT_READY && !selected);
    assert(!memcmp(flash+NEW0,app,img_len));
    assert(resume()==WEB_REQUIRED);
    /* Model a successful external repair. No USB or Web code runs here. */
    memcpy(flash+TABLE,new_bytes,TABLE_LEN);
    web_repairs++;
}

static void finish(void)
{
    for (unsigned i=0; i<8; ++i) {
        int result=resume();
        if (result==WEB_REQUIRED) { recover_table(); continue; }
        if (result==POWER_LOST || result==REBOOT) continue;
        assert(result==DONE && !have_plan && guarded && rtc_reset);
        assert(running.address==NEW0 && !selected && bmc_layout_id()==2);
        assert(!memcmp(flash+NEW0,app,img_len));
        assert(!memcmp(flash,original,TABLE));
        assert(!memcmp(flash+TABLE+SECTOR,original+TABLE+SECTOR,NEW_STORAGE-TABLE-SECTOR));
        assert(!memcmp(flash+0x3a0000,original+0x3a0000,0x60000));
        for (size_t j=NEW_STORAGE; j<NEW_META; j++) assert(flash[j]==0xff);
        assert(!memcmp(flash+NEW_META,saved_logo,sizeof(saved_logo)));
        for (size_t j=0; j<SECTOR; j++) assert(flash[NEW1+j]==0xff);
        if (logo_size)
            for (size_t j=0; j<SECTOR+logo_size; j++) assert(flash[SCRATCH+j]==0xff);
        unsigned done=writes;
        assert(resume()==DONE && writes==done);
        return;
    }
    abort();
}

static void exercise(unsigned slot,unsigned bank,size_t logo,size_t len,bool exhaustive)
{
    prepare(slot,bank,logo,len);
    reset_case(0);
    assert(request()==REBOOT);
    finish();
    assert(!web_repairs && marked==slot+1 && guard_calls==1 && restore_calls==1);
    unsigned points=event, web=0, retry=0, total=0;
    for (unsigned i=1; i<=points; ++i) {
        /* The short image covers every transition. Sample repeated app
         * sectors in the capacity case unless the full sweep was requested. */
        if (!exhaustive && i>10 && i+220<points && i%97!=0) continue;
        reset_case(i);
        int rc=request();
        assert(rc==REBOOT || rc==POWER_LOST);
        if (rc==POWER_LOST && !have_plan) {
            retry++;
            startup();
            assert(request()==REBOOT);
        }
        finish();
        assert(event>=cut && web_repairs<=1);
        web+=web_repairs;
        ++total;
    }
    assert(web==3 && retry==1);
    printf("slot=%u bank=%u logo=%zu app=%zu cut points=%u replay=%u new request=%u external table repair=%u\n",
           slot,bank,logo,len,total,total-web-retry,retry,web);
}

static void reject(const char *id,const char *response)
{
    assert(!strcmp(bmc_migration_request(id),response));
    assert(!have_plan && !writes && !pass_frozen && !logo_frozen);
}

static void request_guards(void)
{
    const char *id="010203040506";
    prepare(0,1,4501,32768);
    reset_case(0);
    assert(bmc_migration_idle());
    reject("010203040507","unsupported");
    power_ok=false;
    reject(id,"power_required");
    power_ok=true;
    synced=false;
    reject(id,"sync_required");
    synced=true;
    logo_ok=false;
    reject(id,"logo_invalid");
    logo_ok=true;
    chip_size>>=1;
    reject(id,"unsupported");
    chip_size=sizeof(flash);
    fuses[0]=EFUSE_DIS_FORCE_DOWNLOAD;
    reject(id,"unsupported");
    fuses[0]=0;
    fuses[1]=EFUSE_DIS_DOWNLOAD_MODE;
    reject(id,"unsupported");
    fuses[1]=0;
    flash[21]^=1;
    reject(id,"unsupported");
    flash[21]^=1;
    fault=BAD_HASH;
    reject(id,"unsupported");
    fault=BAD_NVS;
    assert(!bmc_migration_idle());
    reject(id,"busy");
    fault=NONE;
    boot.address=OLD1;
    reject(id,"busy");
    boot=running;
    fault=BAD_COMMIT;
    assert(request()==REBOOT && !have_plan && !writes);
    assert(!bmc_migration_idle());
    fault=NONE;
    assert(resume()==DONE && !have_plan && !writes);
    assert(bmc_migration_idle());
    fault=LOST_RECEIPT;
    assert(request()==REBOOT && have_plan && plan.phase==REQUESTED);
    assert(!bmc_migration_idle());
    fault=NONE;
    finish();
    assert(!bmc_migration_idle());
    puts("request guards and ambiguous NVS commit/readback passed");
}

static void failure_cases(void)
{
    prepare(1,1,9001,20493);
    reset_case(0);
    assert(request()==REBOOT);
    settling=8;
    charger_attached=false;
    assert(resume()==REBOOT && !settling && charger_attached);
    assert(resume()==REBOOT && bmc_layout_id()==2);
    power_ok=false;
    unsigned held=writes;
    assert(resume()==STOPPED && writes==held && have_plan && !restore_calls);
    power_ok=true;
    settling=7;
    finish();
    assert(!settling);
    const enum fault cases[]={BAD_VERIFY,BAD_OLD_COPY,BAD_NEW_COPY,BAD_LENGTH,BAD_SELECT,BAD_MAC,
        BAD_READBACK,BAD_WRITE,BAD_REGISTER,BAD_BEGIN,BAD_TABLE,BAD_END,BAD_GUARD,LOST_POWER,BAD_CLEAR};
    for (size_t i=0; i<sizeof(cases)/sizeof(*cases); ++i) {
        prepare(cases[i]==BAD_OLD_COPY || cases[i]==BAD_SELECT,1,9001,20493);
        reset_case(0);
        assert(request()==REBOOT);
        fault=cases[i];
        int rc=resume();
        if (fault==BAD_CLEAR) {
            assert(rc==REBOOT);
            rc=resume();
        }
        assert(rc==STOPPED && rescue && have_plan);
        if (fault==BAD_BEGIN || fault==BAD_TABLE || fault==BAD_END || fault==BAD_GUARD)
            assert(guard_calls==1 && guarded==(fault!=BAD_GUARD));
        else if (fault!=BAD_CLEAR) assert(!guard_calls && bmc_layout_id()==1);
        if (fault==BAD_TABLE) assert(!bmc_layout_id());
        unsigned restores=restore_calls;
        fault=NONE;
        power_ok=true;
        finish();
        if (cases[i]==BAD_CLEAR) assert(restores==1 && restore_calls==1);
        assert(web_repairs==(cases[i]==BAD_TABLE));
    }
    prepare(0,0,8191,16384);
    reset_case(0);
    assert(request()==REBOOT);
    desc.app_elf_sha256[0]^=1;
    assert(resume()==STOPPED && !writes);
    desc.app_elf_sha256[0]^=1;
    plan.phase=99;
    assert(resume()==STOPPED && !writes);
    plan.phase=REQUESTED;
    plan.length=BOOT_LOGO_MAX+1;
    assert(resume()==STOPPED && !writes);
    plan.length=logo_size;
    assert(resume()==REBOOT && plan.phase==SNAPSHOT_READY);
    flash[SCRATCH+SECTOR]^=1;
    unsigned before=writes;
    assert(resume()==STOPPED && writes==before);
    flash[SCRATCH+SECTOR]^=1;
    finish();
    puts("guard restoration, rescue routing, copy verification and snapshot CRC passed");
}

int main(void)
{
    bool full=getenv("EPASS_MIGRATE_ALL_CUTS")!=NULL;
    request_guards();
    failure_cases();
    for (unsigned slot=0;slot<=1;slot++) {
        exercise(slot,0,0,3*SECTOR+71,true);
        exercise(slot,0,SECTOR+91,3*SECTOR+71,true);
        exercise(slot,1,SECTOR+91,3*SECTOR+71,true);
        exercise(slot,1,BOOT_LOGO_MAX,BMC_LEGACY_SLOT_BYTES,full);
    }
    return 0;
}
