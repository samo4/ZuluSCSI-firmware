# Patches the SdFat library that PlatformIO downloads (lib_deps), because it
# is fetched from git and cannot be changed in this repository.
#
# FsCache::prepare() bug: when the cache moves to a new sector and reading
# that sector fails, m_buffer already holds part of the new sector's data,
# but m_sector still names the old sector. The next prepare() of the old
# sector returns that buffer without reading it again, the caller changes a
# few bytes and marks it dirty, and the wrong data is written over the old
# sector. On exFAT, directory entries and the partial sectors of file data
# share this cache, so a failed read of a zululog.txt sector followed by a
# directory update wrote log text into the root directory and made the card
# unreadable to other computers.
#
# The fix: forget the cached sector when the read fails. sync() has already
# written any dirty data by then, so nothing is lost.
#
# The script fails the build if it cannot find the code to patch, so a new
# SdFat version is never built without either this fix or a review.

import glob
import os

Import("env")

MARKER = "ZuluSCSI: invalidate on failed read"

OLD = """      if (!m_blockDev->readSector(sector, m_buffer)) {
        DBG_FAIL_MACRO;
        goto fail;
      }"""

NEW = """      if (!m_blockDev->readSector(sector, m_buffer)) {
        // %s: m_buffer may hold part of the
        // new sector and must not be used as the old one.
        invalidate();
        DBG_FAIL_MACRO;
        goto fail;
      }""" % MARKER


def patch_fscache():
    pattern = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"),
                           "SdFat*", "src", "common", "FsCache.cpp")
    files = glob.glob(pattern)
    uses_sdfat = any("SdFat" in dep for dep in env.GetProjectOption("lib_deps", []))
    if not files:
        if uses_sdfat:
            raise RuntimeError("patch_sdfat.py: SdFat is in lib_deps but %s was not found" % pattern)
        # Envs without SdFat (e.g. the porting template) need no patch.
        return
    for path in files:
        with open(path, "r", newline="") as f:
            text = f.read()
        if MARKER in text:
            continue
        old = OLD
        new = NEW
        if "\r\n" in text:
            old = old.replace("\n", "\r\n")
            new = new.replace("\n", "\r\n")
        if text.count(old) != 1:
            raise RuntimeError("patch_sdfat.py: FsCache::prepare() in %s has changed, "
                               "review the cache fix before building" % path)
        with open(path, "w", newline="") as f:
            f.write(text.replace(old, new))
        print("patch_sdfat.py: patched %s" % path)


patch_fscache()
