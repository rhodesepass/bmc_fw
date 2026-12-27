"""Run the migrator against simulated NOR and transactional NVS.

Set EPASS_MIGRATE_ALL_CUTS=1 to sweep every full-size app sector too.
"""
from pathlib import Path
import hashlib
import os
import re
import shutil
import struct
import subprocess
import tempfile
import unittest


TESTS = Path(__file__).resolve().parent
COMMON = [(1, 2, 0x9000, 0x6000, "nvs"), (1, 0, 0xf000, 8192, "otadata"),
          (1, 1, 0x11000, 4096, "phy_init")]
OLD = COMMON + [(0, 0x10, 0x20000, 0x180000, "ota_0"), (0, 0x11, 0x1a0000, 0x180000, "ota_1"),
                (1, 0x41, 0x320000, 0x80000, "boot_logo"), (1, 0x82, 0x3a0000, 0x60000, "storage")]
NEW = COMMON + [(1, 0x82, 0x12000, 0x1d000, "storage"), (1, 0x42, 0x2f000, 0x1000, "logo_meta"),
                (1, 0x41, 0x30000, 0x10000, "boot_logo"), (0, 0x11, 0x40000, 0x1e0000, "ota_1"),
                (0, 0x10, 0x220000, 0x1e0000, "ota_0")]


def table(entries):
    data = b"".join(struct.pack("<HBBII16sI", 0x50aa, kind, sub, offset, size, name.encode(), 0)
                    for kind, sub, offset, size, name in entries)
    return (data + b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(data).digest()).ljust(3072, b"\xff")


def program():
    source = (TESTS.parent / "main/bmc_migrate.c").read_text()
    source = re.sub(r'^#include "[^"]+"$', '', source, flags=re.M)
    source = source.replace('extern const uint8_t _binary_migration_table_start[], _binary_migration_table_end[];',
                            '#define _binary_migration_table_start new_bytes\n'
                            '#define _binary_migration_table_end (new_bytes + sizeof(new_bytes))')
    fixtures = []
    for name, entries in (("old", OLD), ("new", NEW)):
        data = table(entries)
        if f'{name}_table[] = "{hashlib.sha256(data).hexdigest()}"' not in source:
            raise ValueError(f"{name} partition table no longer matches the migration guard")
        fixtures.append(f"static const unsigned char {name}_bytes[] = {{" + ",".join(map(str, data)) + "};")
    stub = (TESTS / "bmc_migrate_host.c").read_text()
    startup = (TESTS.parent / "main/bmc_debug.c").read_text()
    init = startup[startup.index("esp_err_t bmc_debug_init("):]
    entry = init.split("#ifdef EPASS_LAYOUT_MIGRATOR", 1)[1].split("#endif", 1)[0]
    stub = stub.replace('/* boot path */', entry)
    return "\n".join(fixtures) + "\n" + stub.replace('#include "bmc_migrate.c"', source)


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class MigrationTest(unittest.TestCase):
    def test_runtime_layout_selection(self):
        def entries(name, rows):
            parts = [f'{{{t},{s},{a},{n},"{label}",false}}' for t,s,a,n,label in rows]
            return f'static esp_partition_t {name}[] = {{' + ','.join(parts) + '};\n'

        shim = """
#include <assert.h>
#include <stdbool.h>
#include <string.h>
typedef struct { unsigned type, sub, address, size; const char *label; bool encrypted; } esp_partition_t;
typedef esp_partition_t *esp_partition_iterator_t;
enum { ESP_PARTITION_TYPE_APP=0, ESP_PARTITION_TYPE_DATA=1, ESP_PARTITION_SUBTYPE_APP_OTA_0=16,
       ESP_PARTITION_SUBTYPE_APP_OTA_1=17, ESP_PARTITION_SUBTYPE_ANY=255, ESP_PARTITION_TYPE_ANY=255 };
static esp_partition_t *parts;
static size_t count;
static esp_partition_t *esp_partition_find(unsigned t,unsigned s,const char *label) {
    assert(t==255 && s==255 && !label);
    return parts;
}
static esp_partition_t *esp_partition_next(esp_partition_t *p) {
    return p+1 < parts+count ? p+1 : NULL;
}
static esp_partition_t *esp_partition_find_first(unsigned t,unsigned s,const char *label) {
    for (size_t i=0;i<count;i++)
        if (parts[i].type==t && parts[i].sub==s && !strcmp(parts[i].label,label)) return &parts[i];
    return NULL;
}
#define esp_ota_get_running_partition() esp_partition_find_first(0,16,"ota_0")
#define esp_ota_get_next_update_partition(p) esp_partition_find_first(0,17,"ota_1")
"""
        shim += entries("legacy", OLD) + entries("modern", NEW)
        source = (TESTS.parent / "main/bmc_layout.c").read_text()
        source = source.replace('#include "esp_partition.h"', '').replace('#include "esp_ota_ops.h"', '')
        main = """
int main(void) {
    parts=legacy; count=7;
    assert(bmc_layout_id()==1 && bmc_layout_slot_size()==0x180000);
    legacy[5].label="d1s_spl"; legacy[5].sub=0x40;
    assert(bmc_layout_id()==1);
    legacy[5].label="other";
    assert(!bmc_layout_id());
    legacy[5]=legacy[6]; count=6;
    assert(bmc_layout_id()==1);
    parts=modern; count=8;
    assert(bmc_layout_id()==2 && bmc_layout_slot_size()==0x1e0000 && !strcmp(bmc_layout_slot(),"ota_0"));
    modern[4].encrypted=true;
    assert(!bmc_layout_id());
    modern[4].encrypted=false;
    modern[7].address=0x40000;
    assert(!bmc_layout_id());
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "layout"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", TESTS.parent / "main",
                            "-x", "c", "-", "-o", binary], input=shim + source + main, text=True, check=True)
            subprocess.run([binary], check=True)

    def test_nor_power_loss(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "migrate"
            subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-x", "c",
                            "-", "-o", binary], input=program(), text=True, check=True)
            subprocess.run([binary], check=True, timeout=300 if os.getenv("EPASS_MIGRATE_ALL_CUTS") else 60)


if __name__ == "__main__":
    unittest.main()
