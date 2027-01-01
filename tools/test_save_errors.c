// A save that can't be written never reaches the game as an error (its SDK aborts on any failed fs call) and never
// touches the committed save: the failed save is dropped whole, the player is warned once, the next save works.
#include "test_host_fs.h"

static char path[1200], pending[1250];

// open slot.bin for writing, write bytes, close; every step must succeed for the game
static void save(Service *mount, const void *bytes, size_t n) {
    IpcResp opened = open_file(mount, "/slot.bin", 2); assert(!opened.result && opened.nobjects == 1);
    assert(!write_file(opened.objects[0], bytes, n, 0)); close_file(opened.objects[0]);
}
// one path command of the filesystem (1 delete, 2 make a folder, 5 rename to p2, 13 empty a folder, 0 create of 32 bytes)
static uint32_t path_op(Service *mount, unsigned cmd, const char *p, const char *p2) {
    uint64_t args[2] = {0, 32};
    IpcReq q = {.cmd=cmd, .data=(const uint8_t *)args, .nx=2};
    q.x[0].addr = (uintptr_t)p; q.x[1].addr = (uintptr_t)p2;
    IpcResp r = {0}; filesystem(mount, &q, &r); return r.result;
}
static void write_byte(Service *mount, const char *p, char c) {
    IpcResp opened = open_file(mount, p, 2); assert(!opened.result && opened.nobjects == 1);
    assert(!write_file(opened.objects[0], &c, 1, 0)); close_file(opened.objects[0]);
}
static int byte_of(HostFs *fs, const char *p) {  // (-1: no such file)
    char full[1300]; snprintf(full, sizeof full, "%s%s", fs->root, p);
    return access(full, F_OK) ? -1 : first_byte(full);
}
static int entries(const char *dir) {
    int n = 0; DIR *d = opendir(dir); if (!d) return -1;
    struct dirent *e; while ((e = readdir(d))) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
    closedir(d); return n;
}
// What EoW does to copy a file of six saves: save.meta, the other file's folder emptied and made, 18 files created and
// written, one Commit. fail_at: that file's writes fail (-1: none).
#define NSAVES 6
static const char *const parts[3] = {"main", "thumb", "maps"};
static void copy_six(Service *mount, char c, int fail_at) {
    char p[64];
    write_byte(mount, "/save.meta", c);
    assert(!path_op(mount, 13, "/slot01", ""));
    path_op(mount, 2, "/slot01", "");
    for (int i = 0; i < NSAVES * 3; i++) {
        snprintf(p, sizeof p, "/slot01/file%02d", i / 3);
        if (i % 3 == 0) assert(!path_op(mount, 2, p, ""));
        snprintf(p + strlen(p), sizeof p - strlen(p), "/%s.bin", parts[i % 3]);
        assert(!path_op(mount, 0, p, ""));
        if (i == fail_at) written = 0, write_fail_after = 0;
        write_byte(mount, p, (char)(c + i));
        write_fail_after = -1;
    }
}
static void assert_six(HostFs *fs, char c) {
    char p[64];
    assert(byte_of(fs, "/save.meta") == c);
    for (int i = 0; i < NSAVES * 3; i++) {
        snprintf(p, sizeof p, "/slot01/file%02d/%s.bin", i / 3, parts[i % 3]);
        assert(byte_of(fs, p) == c + i);
        strlcat(p, ".pending", sizeof p); assert(byte_of(fs, p) == -1);
    }
}
static void assert_clean(HostFs *fs) { assert(!fs->npending && access(pending, F_OK)); }

int main(int argc, char **argv) {
    assert(argc == 2);
#ifdef _WIN32
    _set_fmode(_O_BINARY);
#endif
    HostFs fs = {.journaled=true}; strlcpy(fs.root, argv[1], sizeof fs.root);
    Service mount = {.state=&fs};
    char other[1200];
    snprintf(path, sizeof path, "%s/slot.bin", argv[1]);
    snprintf(pending, sizeof pending, "%s.pending", path);
    put_file(path, 0x11, 32);

    // Staging fails (the working copy's path is blocked): the game still gets a file that takes
    // its writes and reads them back, the Commit succeeds, and the committed save is untouched.
    assert(!mkdir(pending, 0755));
    IpcResp opened = open_file(&mount, "/slot.bin", 2); assert(!opened.result);
    assert(((HostFile *)opened.objects[0]->state)->scratch && notices == 1);
    assert(!write_file(opened.objects[0], "s", 1, 0));
    char got = 0;
    assert(pread(((HostFile *)opened.objects[0]->state)->fd, &got, 1, 0) == 1 && got == 's');
    close_file(opened.objects[0]);
    assert(!commit_mount(&mount) && first_byte(path) == 0x11 && !fs.npending);
    assert(!rmdir(pending));
    // A missing file is still "path not found" (the game creates it first) and leaves nothing behind.
    assert(open_file(&mount, "/missing.bin", 2).result == FS_PATH_NOT_FOUND);
    snprintf(other, sizeof other, "%s/missing.bin.pending", argv[1]);
    assert(access(other, F_OK));

    // Short and interrupted writes complete the whole buffer.
    const char bytes[] = "a complete save write";
    written = 0; write_limit = 3; write_interrupts = 2;
    save(&mount, bytes, sizeof bytes);
    assert(written == sizeof bytes && !write_interrupts && first_byte(path) == 0x11);
    write_limit = 0;
    assert(!commit_mount(&mount) && first_byte(path) == 'a');
    assert_clean(&fs);

    // A failed write (disk full after a short write, a zero-byte write) or flush: the game is told it worked, the
    // Commit drops that save and the committed one stays.
    written = 0; write_fail_after = 4;
    save(&mount, "bbbbbbbbbb", 10); write_fail_after = -1;
    assert(!commit_mount(&mount) && first_byte(path) == 'a'); assert_clean(&fs);
    write_zero = 1; save(&mount, "c", 1); write_zero = 0;
    assert(!commit_mount(&mount) && first_byte(path) == 'a'); assert_clean(&fs);
    opened = open_file(&mount, "/slot.bin", 2); assert(!opened.result);
    assert(!write_file(opened.objects[0], "d", 1, 0));
    IpcReq flush = {.cmd=2}; IpcResp response = {0};
    sync_error = 1; file(opened.objects[0], &flush, &response); sync_error = 0;
    assert(!response.result); close_file(opened.objects[0]);
    assert(!commit_mount(&mount) && first_byte(path) == 'a'); assert_clean(&fs);

    // The Commit itself fails (syncing the working copy): success for the game, committed save kept, copy dropped.
    save(&mount, "e", 1);
    sync_error = 1; assert(!commit_mount(&mount)); sync_error = 0;
    assert(first_byte(path) == 'a'); assert_clean(&fs);

    // One file's replace fails: none of the Commit lands, the files replaced before it get their last save back.
    char second[1200];
    snprintf(other, sizeof other, "%s/other.bin", argv[1]); put_file(other, 'x', 32);
    snprintf(second, sizeof second, "%s/second.bin", argv[1]); put_file(second, 'x', 32);
    write_byte(&mount, "/other.bin", 'y'); save(&mount, "f", 1); write_byte(&mount, "/second.bin", 'y');
    assert(!unlink(path) && !mkdir(path, 0755));
    assert(!commit_mount(&mount) && first_byte(other) == 'x' && first_byte(second) == 'x'); assert_clean(&fs);
    assert(!rmdir(path)); put_file(path, 'a', 32);

#ifndef _WIN32
    // (the same when the replace itself fails, after the first file's went through)
    write_byte(&mount, "/other.bin", 'y'); save(&mount, "f", 1); write_byte(&mount, "/second.bin", 'y');
    rename_fail = path;
    assert(!commit_mount(&mount) && first_byte(other) == 'x' && first_byte(second) == 'x' && first_byte(path) == 'a');
    assert_clean(&fs);
    // (and when the last save can't be put back either: it's kept beside the save folder, not lost)
    char kept[1300]; snprintf(kept, sizeof kept, "%s.kept", argv[1]);
    assert(!path_op(&mount, 1, "/slot.bin", "")); write_byte(&mount, "/other.bin", 'y');
    rename_fail_all = 1; write_fail_after = 0; written = 0; write_byte(&mount, "/second.bin", 'y'); write_fail_after = -1;
    assert(!commit_mount(&mount) && first_byte(other) == 'x' && access(path, F_OK) && entries(kept) == 1);
    rename_fail = NULL; rename_fail_all = 0; put_file(path, 'a', 32); assert_clean(&fs);
#endif

    // A copy of six saves (19 files in one Commit) lands whole, also over a file already used.
    char undo[1300], slot1[1200];
    snprintf(undo, sizeof undo, "%s.undo", argv[1]); snprintf(slot1, sizeof slot1, "%s/slot01", argv[1]);
    snprintf(other, sizeof other, "%s/save.meta", argv[1]); put_file(other, 'M', 32);
    // the first copy fails (its first, a middle, the last file): no trace of it, save.meta included
    for (int i = 0; i < NSAVES * 3; i += i ? 8 : 9) {
        copy_six(&mount, 'A', i);
        assert(!commit_mount(&mount) && byte_of(&fs, "/save.meta") == 'M' && entries(slot1) == -1);
        assert(access(undo, F_OK)); assert_clean(&fs);
    }
    copy_six(&mount, 'A', -1); assert(!commit_mount(&mount)); assert_six(&fs, 'A');
    // over a used file, one that holds more: the old save doesn't stay mixed in
    snprintf(other, sizeof other, "%s/slot01/file09", argv[1]); assert(!mkdir(other, 0755));
    strlcat(other, "/main.bin", sizeof other); put_file(other, 'z', 32);
    // (a failed one first: all of the used file is back)
    copy_six(&mount, 'a', 10); assert(!commit_mount(&mount)); assert_six(&fs, 'A');
    assert(byte_of(&fs, "/slot01/file09/main.bin") == 'z' && entries(slot1) == NSAVES + 1 && access(undo, F_OK));
    copy_six(&mount, 'a', -1); assert(!commit_mount(&mount)); assert_six(&fs, 'a');
    assert(entries(slot1) == NSAVES && access(undo, F_OK));

    // A file deleted or renamed after it was written: not brought back by the Commit; its new name gets the write.
    write_byte(&mount, "/slot01/file00/main.bin", '1'); assert(!path_op(&mount, 1, "/slot01/file00/main.bin", ""));
    write_byte(&mount, "/slot01/file01/main.bin", '2');
    assert(!path_op(&mount, 5, "/slot01/file01/main.bin", "/slot01/file01/new.bin"));
    write_byte(&mount, "/slot01/file02/main.bin", '3'); assert(!path_op(&mount, 6, "/slot01/file02", "/slot01/moved"));
    assert(path_op(&mount, 1, "/slot01/none.bin", "") == FS_PATH_NOT_FOUND);
    assert(!commit_mount(&mount));
    assert(byte_of(&fs, "/slot01/file00/main.bin") == -1 && byte_of(&fs, "/slot01/file01/main.bin") == -1);
    assert(byte_of(&fs, "/slot01/file01/new.bin") == '2' && byte_of(&fs, "/slot01/moved/main.bin") == '3');
    assert(entries(slot1) == NSAVES && access(undo, F_OK));
    // The same in a Commit that fails: everything is where it was.
    write_byte(&mount, "/slot01/moved/main.bin", '4'); assert(!path_op(&mount, 6, "/slot01/moved", "/slot01/file02"));
    assert(!path_op(&mount, 1, "/slot01/file01/new.bin", ""));
    write_fail_after = 0; written = 0; write_byte(&mount, "/save.meta", '5'); write_fail_after = -1;
    assert(!commit_mount(&mount));
    assert(byte_of(&fs, "/slot01/moved/main.bin") == '3' && byte_of(&fs, "/slot01/file01/new.bin") == '2');
    assert(byte_of(&fs, "/slot01/file02/main.bin") == -1 && byte_of(&fs, "/save.meta") == 'a' && access(undo, F_OK));
    // Leftovers in the undo folder don't get in the way, and DeleteFile leaves a folder alone.
    assert(!mkdir(undo, 0755));
    for (int i = 0; i < 400; i++) { snprintf(other, sizeof other, "%s/%d", undo, i); put_file(other, 'o', 1); }
    assert(path_op(&mount, 1, "/slot01/file03", "") && entries(slot1) == NSAVES);
    assert(!path_op(&mount, 1, "/slot01/file03/main.bin", ""));
    write_fail_after = 0; written = 0; write_byte(&mount, "/save.meta", '5'); write_fail_after = -1;
    assert(!commit_mount(&mount) && byte_of(&fs, "/slot01/file03/main.bin") == 'a' + 9);
    assert(entries(undo) == 400); rm_rf(undo, false);
    // Working copies a crash left in a folder of the save folder are dropped.
    snprintf(other, sizeof other, "%s/slot01/file03/main.bin.pending", argv[1]); put_file(other, 'p', 4);
    drop_stale(argv[1]); assert(access(other, F_OK) && byte_of(&fs, "/slot01/file03/main.bin") == 'a' + 9);
#ifdef _WIN32
    put_file(second, 'x', 32); write_byte(&mount, "/second.bin", 'y');
    save(&mount, "g", 1);  // (a reader holding the file blocks the replace: the file replaced before it goes back too)
    HANDLE locked = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    assert(locked != INVALID_HANDLE_VALUE);
    assert(!commit_mount(&mount) && first_byte(path) == 'a' && first_byte(second) == 'x'); assert_clean(&fs);
    CloseHandle(locked);
#endif
    // Once the problem is gone, the next save is committed as usual.
    save(&mount, "h", 1);
    assert(!commit_mount(&mount) && first_byte(path) == 'h'); assert_clean(&fs);
    assert(notices == 1);  // (one warning per run)

    // Read errors and invalid read requests are not successful empty reads.
    char actual[8];
    HostFile bad = {.fd=-1}; Service bad_file = {.state=&bad};
    uint64_t args[3] = {0, 0, sizeof actual};
    IpcReq read = {.cmd=0, .data=(const uint8_t *)args, .nb=1};
    read.b[0] = (IpcBuf){(uintptr_t)actual, sizeof actual}; response = (IpcResp){0};
    file(&bad_file, &read, &response); assert(response.result);
    args[1] = (uint64_t)-1; response = (IpcResp){0};
    opened = open_file(&mount, "/slot.bin", 1); assert(!opened.result);
    file(opened.objects[0], &read, &response); assert(response.result == MAKE_RESULT(2, 6001));
    close_file(opened.objects[0]);

    // Non-journaled mounts (SD card) keep their in-place writes and still report write errors.
    fs.journaled = false;
    opened = open_file(&mount, "/slot.bin", 2); assert(!opened.result);
    assert(!write_file(opened.objects[0], "i", 1, 0));
    write_fail_after = 0; written = 0;
    assert(write_file(opened.objects[0], "j", 1, 0)); write_fail_after = -1;
    close_file(opened.objects[0]);
    assert(first_byte(path) == 'i' && !fs.npending && !commit_mount(&mount));
    puts("Save errors: a 19-file commit, all or nothing, staging, short writes, write/flush/commit failures (game told success, committed save kept), "
         "recovery and SD behavior passed");
}
