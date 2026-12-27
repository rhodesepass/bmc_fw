#include <stdio.h>
#include <stdlib.h>
#include "boot_logo_stub.h"
#include "../main/boot_logo.c"

#ifdef EPASS_UNIFIED_SPL
#define BASE_SIZE 0x13000
#else
#define BASE_SIZE 0xdc00
#endif
static uint8_t flash[LEGACY_SIZE], snapshot[LEGACY_SIZE], base[BASE_SIZE], asset[BOOT_LOGO_MAX];
uint32_t bootinfo_sum = 0x206050;
static esp_app_desc_t app;
static esp_partition_t partition = {LEGACY_BASE, LEGACY_SIZE};
static esp_partition_t single = {LOGO_BASE, BOOT_LOGO_MAX}, header = {META_BASE, SECTOR};
static unsigned slot_seen, flash_ops, read_bytes, fail_op, table, busy_slot;
static int mutex;
static boot_logo_info_t view;
static const uint8_t *payload;

const esp_app_desc_t *esp_app_get_description(void) { return &app; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &mutex; }
int xSemaphoreTake(SemaphoreHandle_t m, unsigned t)
{
    assert(m == &mutex && t == 0);
    if (*m) return 0;
    *m = 1;
    return 1;
}
void xSemaphoreGive(SemaphoreHandle_t m) { assert(*m); *m = 0; }
bool spl_nand_logo_begin_write(unsigned slot)
{
    if (busy_slot == slot) return false;
    if (slot_seen == slot) slot_seen = 0;
    return true;
}
void spl_nand_logo_publish(unsigned slot, const uint8_t *p, const boot_logo_info_t *info)
{
    slot_seen = slot;
    payload = p;
    view = *info;
}
const esp_partition_t *esp_partition_find_first(int type, int sub, const char *name)
{
    assert(type == ESP_PARTITION_TYPE_DATA);
    if (table == 1 && sub == 0x40 && !strcmp(name, "d1s_spl")) return &partition;
    if (table == 2 && sub == 0x41 && !strcmp(name, "boot_logo")) return &partition;
    if ((table == 4 || table == 5) && sub == 0x41 && !strcmp(name, "boot_logo")) return &single;
    if ((table == 4 || table == 6) && sub == 0x42 && !strcmp(name, "logo_meta")) return &header;
    return NULL;
}
esp_err_t esp_partition_register_external(void *chip, unsigned off, unsigned n, const char *name,
                                          int type, int sub, const esp_partition_t **out)
{
    assert(!chip && off == LEGACY_BASE && n == LEGACY_SIZE && !strcmp(name,"boot_logo"));
    assert(type == ESP_PARTITION_TYPE_DATA && sub == 0x41);
    if (table == 3) return ESP_ERR_INVALID_ARG;
    *out = &partition;
    return ESP_OK;
}
static size_t address(const esp_partition_t *p, size_t off, size_t n)
{
    assert(off + n <= p->size);
    if (table == 4) {
        assert(p == &single || p == &header);
        return p->address - META_BASE + off;
    }
    assert(p == &partition);
    return off;
}
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *out, size_t n)
{
    off = address(p,off,n);
    read_bytes += n;
    memcpy(out, flash + off, n);
    return ESP_OK;
}
esp_err_t esp_partition_mmap(const esp_partition_t *p, size_t off, size_t n,
                             int mem, const void **out, esp_partition_mmap_handle_t *h)
{
    off = address(p,off,n);
    assert(mem == ESP_PARTITION_MMAP_DATA);
    *out = flash + off;
    *h = 1;
    return ESP_OK;
}
esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    off = address(p,off,n);
    bool fail = ++flash_ops == fail_op;
    for (size_t i = 0; i < (fail ? n/2 : n); ++i) flash[off+i] &= ((const uint8_t *)src)[i];
    return fail ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    off = address(p,off,n);
    assert(!(off%SECTOR) && !(n%SECTOR));
    bool fail = ++flash_ops == fail_op;
    memset(flash + off, 0xff, fail ? n/2 : n);
    return fail ? ESP_FAIL : ESP_OK;
}

static void word(uint8_t *p, uint32_t value) { memcpy(p, &value, 4); }
static uint32_t egonsum(const uint8_t *data, size_t size)
{
    uint32_t s = 0;
    for (size_t i=0; i<size; i+=4) s += i==12 ? 0x5f0a6c39u : le32(data+i);
    return s;
}
static void build(void)
{
    memset(base, 0x69, sizeof(base));
    memcpy(base+4,"eGON.BT0",8);
    word(base+16,sizeof(base)); word(base+0x30,LOGO_FORMAT);
    word(base+0x34,sizeof(base)); word(base+0x38,0x1e000); word(base+0x3c,0);
    word(base+12,egonsum(base,sizeof(base)));
}
static int reboot(void)
{
    part=NULL; writer=NULL; generation=active_bank=stored_len=0; have_record=false; mutex=0;
    memset(mapped,0,sizeof(mapped)); memset(&current,0,sizeof(current));
    slot_seen=flash_ops=read_bytes=fail_op=busy_slot=0; payload=NULL;
    int rc=boot_logo_init(base,sizeof(base));
    if (!rc) assert(read_bytes == (table == 4 ? 1 : 2)*sizeof(logo_record_t));
    return rc;
}
typedef struct { size_t pos; bool expire; } stream_t;
static bool receive(void *opaque, uint8_t *out, size_t n)
{
    stream_t *s=opaque;
    if (!n) return !s->expire;
    memcpy(out,asset+s->pos,n);
    s->pos+=n;
    return true;
}
static int upload(size_t n, bool expire)
{
    stream_t s={.expire=expire}; return boot_logo_set(n, receive, &s);
}
static void check(size_t n)
{
    boot_logo_info_t i;
    assert(boot_logo_get(&i)==ESP_OK && i.gzip_len==n);
    if (!n) { assert(!slot_seen && !i.gzip_crc32 && i.egon_len==sizeof(base) &&
                     i.egon_checksum==egonsum(base,sizeof(base))+bootinfo_sum); return; }
    assert(slot_seen && payload && i.gzip_crc32 == crc32(0,payload,n));
#ifdef EPASS_UNIFIED_SPL
    assert(i.capacity == 65536 && i.egon_len == sizeof(base));
    assert(i.egon_checksum == egonsum(base,sizeof(base)) + bootinfo_sum);
#else
    uint8_t virtual[0x1e000]={0};
    assert(i.egon_len<=sizeof(virtual) && i.egon_len%1024==0 && i.egon_len>=sizeof(base)+n);
    memcpy(virtual,base,sizeof(base)); word(virtual+16,i.egon_len); word(virtual+0x3c,n);
    memcpy(virtual+sizeof(base),payload,n);
    assert(egonsum(virtual,i.egon_len)+bootinfo_sum==i.egon_checksum);
#endif
}
int main(int argc, char **argv)
{
    assert(argc==3); FILE *f=fopen(argv[1],"rb"); assert(f);
    assert(fread(asset,1,sizeof(asset),f)==sizeof(asset)); fclose(f);
    memset(flash,0xff,sizeof(flash)); build();
    table=3; assert(reboot()!=ESP_OK && upload(1,false)!=ESP_OK);
    for (table=0;table<3;table++) { assert(reboot()==ESP_OK); check(0); }
    table=2;
    assert(upload(65537,false)==ESP_ERR_INVALID_SIZE);
    assert(upload(65536,false)==ESP_OK); check(65536);
    assert(reboot()==ESP_OK); check(65536);
    bootinfo_sum++;
    assert(reboot()==ESP_OK); check(65536);
    bootinfo_sum--;
    assert(reboot()==ESP_OK); check(65536);
    memcpy(snapshot,flash,sizeof(flash));
    /* Corrupt a compressed byte, preserving the record, header and ISIZE.
     * An older valid bank must not silently replace the user's last choice. */
    assert(upload(65536,false)==ESP_OK && slot_seen==2);
    flash[BANK_SIZE + SECTOR + 65536 - 12] ^= 1;
    assert(reboot()==ESP_OK); check(0);
    bootinfo_sum++;
    assert(reboot()==ESP_OK); check(0);
    bootinfo_sum--;
    assert(upload(0,false)==ESP_OK);
    assert(reboot()==ESP_OK); check(0);
    assert(upload(65536,false)==ESP_OK);
    assert(reboot()==ESP_OK); check(65536);
    memcpy(flash,snapshot,sizeof(flash)); assert(reboot()==ESP_OK); check(65536);
    f=fopen(argv[2],"rb"); assert(f);
    size_t wrong_len=fread(asset,1,sizeof(asset),f); fclose(f);
    assert(upload(wrong_len,false)==ESP_ERR_INVALID_ARG);
    assert(reboot()==ESP_OK); check(65536);
    f=fopen(argv[1],"rb"); assert(f);
    assert(fread(asset,1,sizeof(asset),f)==sizeof(asset)); fclose(f);
    busy_slot=2; assert(upload(65536,false)==ESP_ERR_INVALID_STATE); busy_slot=0;
    assert(upload(65536,true)!=ESP_OK);
    assert(reboot()==ESP_OK); check(65536);
    /* Fail halfway through each erase/write, including the final commit word. */
    for (unsigned cut=1;cut<=67;cut++) {
        memcpy(flash,snapshot,sizeof(flash)); assert(reboot()==ESP_OK); fail_op=cut;
        assert(upload(65536,false)!=ESP_OK);
        assert(reboot()==ESP_OK); check(65536); assert(slot_seen==1);
    }
    app.app_elf_sha256[0]++;
    base[200]++; word(base+12,egonsum(base,sizeof(base)));
    assert(reboot()==ESP_OK); check(65536);
    assert(upload(0,false)==ESP_OK); check(0);
    assert(reboot()==ESP_OK); check(0);
    flash[BANK_SIZE+4]^=1; assert(reboot()==ESP_OK); check(65536);
    puts("A/B power cut, gap and legacy partition, 64 KiB eGON, firmware rebind and fallback passed");
    table=5; assert(reboot()!=ESP_OK);
    table=6; assert(reboot()!=ESP_OK);
    table=4;
    header.address += SECTOR; assert(reboot()!=ESP_OK); header.address -= SECTOR;
    single.size -= SECTOR; assert(reboot()!=ESP_OK); single.size += SECTOR;
    memset(flash,0xff,sizeof(flash));
    assert(reboot()==ESP_OK); check(0);
    assert(upload(65536,false)==ESP_OK && slot_seen==1); check(65536);
#ifdef EPASS_UNIFIED_SPL
    /* A pre-existing SC8L record may have the same layout but different eGON fields. */
    logo_record_t legacy;
    memcpy(&legacy,flash,sizeof(legacy));
    legacy.egon_len = legacy.base_len + 65536;
    legacy.egon_checksum += 2*65536 + legacy.payload_sum;
    legacy.record_crc = esp_rom_crc32_le(0,(const uint8_t *)&legacy,offsetof(logo_record_t,record_crc));
    memcpy(flash,&legacy,sizeof(legacy));
    assert(reboot()==ESP_OK); check(65536);
#endif
    memcpy(snapshot,flash,sizeof(flash));
    assert(reboot()==ESP_OK); check(65536);
    busy_slot=1;
    assert(upload(65536,false)==ESP_ERR_INVALID_STATE && !flash_ops); check(65536);
    busy_slot=0;
    assert(upload(65536,true)==ESP_ERR_INVALID_STATE && !flash_ops); check(65536);
    assert(upload(65536,false)==ESP_OK && slot_seen==1 && flash_ops==68);
    for (unsigned cut=1;cut<=68;cut++) {
        memcpy(flash,snapshot,sizeof(flash)); assert(reboot()==ESP_OK);
        fail_op=cut;
        assert(upload(65536,false)!=ESP_OK); check(0);
        assert(reboot()==ESP_OK); check(0);
        assert(upload(65536,false)==ESP_OK); check(65536);
        assert(!memcmp(flash+SECTOR+BOOT_LOGO_MAX,snapshot+SECTOR+BOOT_LOGO_MAX,
                       sizeof(flash)-SECTOR-BOOT_LOGO_MAX));
    }
    flash[SECTOR+2048]^=1;
    assert(reboot()==ESP_OK); check(0);
    assert(upload(65536,false)==ESP_OK); check(65536);
    assert(upload(0,false)==ESP_OK); check(0);
    assert(reboot()==ESP_OK); check(0);
    puts("single 64 KiB image, 68 interrupted writes, reboot, reset and CRC fallback passed");
}
