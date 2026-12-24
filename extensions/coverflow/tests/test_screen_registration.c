/* Run the SDK catalog registrar with simulated Silver objects. Only the
 * open/publish operations below stand in for the UI task. */
#include "hb_app_bundle.h"
#include "hb_silver_icon.h"
#include "hb_silver_res.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int opened, published, linked;
static int obj, node;
static const void *backing;
static unsigned backing_len;
static const unsigned screen_tag = 0x48425344u;

void *hb_silver_resdb_open(void *storage, const void *blob, unsigned len)
{
    assert(storage == &obj);
    opened++;
    backing = blob;
    backing_len = len;
    return storage;
}

int hb_silver_resdb_publish(void *db, unsigned tag, void *storage)
{
    assert(!linked && db == &obj && storage == &node && tag == screen_tag);
    published++;
    return linked = 1;
}

int hb_silver_resdb_has_tag(unsigned tag) { return tag == screen_tag ? linked : tag == 0x48426170u; }
void hb_silver_resdb_unpublish(void *storage) { assert(!storage); }
int hb_silver_icon_live(void) { return 0; }
long hb_silver_icon_register_lazy(int n, void *(*alloc)(uint32_t)) { return 0; }
long hb_silver_icon_refresh(void) { return 0; }
void hb_silver_icon_set_name(int k, const char *name) {}
void hb_silver_icon_set_hash(int k, uint32_t hash, int bundled) {}
void hb_silver_home_add_item(const char *id, int label, int icon) {}
void hb_silver_home_ensure_capacity(int n) {}
void hb_silver_home_trim_pages(void) {}
void hb_silver_home_reload(void) {}

static void *unused_alloc(uint32_t size) { abort(); }

static int register_pack(const void *pack)
{
    hb_app_launch_t app;
    int count = hb_app_register_pack(pack, unused_alloc, NULL, &app, 1,
                                     &obj, &node, 0, NULL);
    if (count) {
        assert(app.screen_id == 0x0dad8002 && app.layout_id == 0x0dad8001);
        assert(strcmp(app.sbid, "hb.old") == 0);
    }
    return count;
}

static size_t read_fixture(const char *path, void *buf, size_t capacity)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t n = fread(buf, 1, capacity, f);
    assert(n > 0 && n < capacity && feof(f));
    assert(fclose(f) == 0);
    return n;
}

int main(int argc, char **argv)
{
    assert(argc == 4);
    assert(!strcmp(argv[3], "old-first") || !strcmp(argv[3], "empty-first"));
    const hb_app_pack_t empty = {HB_APP_PACK_MAGIC, 1, 0};
    _Alignas(4) unsigned char old[4096], expected[4096];
    read_fixture(argv[1], old, sizeof(old));
    size_t expected_size = read_fixture(argv[2], expected, sizeof(expected));
    assert(!hb_host_screens_ready());
    int old_first = !strcmp(argv[3], "old-first");
    assert(register_pack(old_first ? (const void *)old : &empty) == old_first);
    assert(hb_host_screens_ready());
    assert(register_pack(old) == 1);
    assert(register_pack(&empty) == 0);
    assert(opened == 1 && published == 1 && backing_len == expected_size);
    assert(memcmp(backing, expected, expected_size) == 0);
    linked = 0; /* UI task rebuilt the resource list while the module stayed live. */
    assert(!hb_host_screens_ready());
    assert(register_pack(&empty) == 0 && published == 2 && opened == 1);
    puts("PASS: immutable host screens survive app catalog and UI-list refresh");
}
