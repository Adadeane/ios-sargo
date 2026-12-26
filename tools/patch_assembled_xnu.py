#!/usr/bin/env python3
"""Patch the assembled XNU tree with sargo eMMC driver, root hooks, timer PPI, and Cryptex VFS fallback."""
import os
import shutil
import sys

failures = []


def patch_file(path, target, replacement, desc):
    if not os.path.exists(path):
        print(f"[sargo-xnu] WARNING: {path} not found for {desc}")
        failures.append(desc)
        return False
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        content = f.read()
    if replacement in content:
        print(f"[sargo-xnu] Already patched {desc} in {os.path.basename(path)}")
        return True
    if content.count(target) == 1:
        content = content.replace(target, replacement, 1)
        with open(path, "w", encoding="utf-8") as f:
            f.write(content)
        print(f"[sargo-xnu] Patched {desc} in {os.path.basename(path)}")
        return True
    target_norm = target.replace("\r\n", "\n")
    content_norm = content.replace("\r\n", "\n")
    if content_norm.count(target_norm) == 1:
        content_norm = content_norm.replace(target_norm, replacement.replace("\r\n", "\n"), 1)
        with open(path, "w", encoding="utf-8") as f:
            f.write(content_norm)
        print(f"[sargo-xnu] Patched {desc} (normalized) in {os.path.basename(path)}")
        return True
    print(f"[sargo-xnu] ERROR: expected exactly one target for {desc} in {os.path.basename(path)}")
    failures.append(desc)
    return False


def main():
    if len(sys.argv) < 2:
        print("Usage: patch_assembled_xnu.py <assembled-xnu-tree-dir> [sargo-repo-dir]")
        sys.exit(1)

    xnu_dir = os.path.abspath(sys.argv[1])
    sargo_dir = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

    print(f"[sargo-xnu] XNU tree dir: {xnu_dir}")
    print(f"[sargo-xnu] Sargo dir:    {sargo_dir}")

    # 1. Copy drivers/board/sdhci.c into bsd/dev/board/sdhci.c
    src_sdhci = os.path.join(sargo_dir, "drivers", "board", "sdhci.c")
    dst_sdhci = os.path.join(xnu_dir, "bsd", "dev", "board", "sdhci.c")
    os.makedirs(os.path.dirname(dst_sdhci), exist_ok=True)
    shutil.copy2(src_sdhci, dst_sdhci)
    print(f"[sargo-xnu] Copied sdhci.c to {dst_sdhci} ({os.path.getsize(dst_sdhci)} bytes)")

    # 2. Append bsd/dev/board/sdhci.c to bsd/conf/files
    files_conf = os.path.join(xnu_dir, "bsd", "conf", "files")
    with open(files_conf, "r", encoding="utf-8", errors="ignore") as f:
        fc = f.read()
    if "bsd/dev/board/sdhci.c" not in fc:
        with open(files_conf, "a", encoding="utf-8") as f:
            f.write("\nbsd/dev/board/sdhci.c\t\tstandard\n")
        print("[sargo-xnu] Registered bsd/dev/board/sdhci.c in bsd/conf/files")

    # 3. Hook sdhciroot0 / ufsroot0 and fixed unit 1 for RAMDisk1 in IOKitBSDInit.cpp
    iokit_cpp = os.path.join(xnu_dir, "iokit", "bsddev", "IOKitBSDInit.cpp")
    hook_target = """\
\t\t\tregEntry->release();                                                            /* Toss the entry */
\t\t}
\t}"""
    hook_repl = """\
\t\t\tregEntry->release();                                                            /* Toss the entry */
\t\t}
\t}

\t/* SARGO: root on eMMC (bsd/dev/board/sdhci.c) */
\tif (strcmp(rdBootVar, "sdhciroot0") == 0 || strcmp(rdBootVar, "ufsroot0") == 0) {
\t\textern int sargo_sdhci_rootdev(dev_t *dev);
\t\tOSSafeReleaseNULL(matching);
\t\tint sdhci_error = sargo_sdhci_rootdev(root);
\t\tif (sdhci_error) {
\t\t\tpanic("IOFindBSDRoot: SARGO SDHCI root %s unavailable: %d", rdBootVar, sdhci_error);
\t\t}
\t\tstrlcpy(rootName, rdBootVar, rootNameSize);
\t\tIOLog("BSD root: %s, major %d, minor %d\\n", rootName, major(*root), minor(*root));
\t\t*oflags = 0;
\t\tgoto iofrootx;
\t}"""
    patch_file(iokit_cpp, hook_target, hook_repl, "sdhciroot0 hook")

    md1_target = "(void)mdevadd(-1, ml_static_ptovirt(ramdParms[0]) >> 12, (unsigned int) (ramdParms[1] >> 12), 0);"
    md1_repl = "(void)mdevadd(1, ml_static_ptovirt(ramdParms[0]) >> 12, (unsigned int) (ramdParms[1] >> 12), 0);"
    patch_file(iokit_cpp, md1_target, md1_repl, "RAMDisk1 unit 1")

    wait_target = "if (PE_parse_boot_argn(\"rd\", rdEarly, sizeof(rdEarly)) && rdEarly[0] == 'm' && rdEarly[1] == 'd') {"
    wait_repl = "if (PE_parse_boot_argn(\"rd\", rdEarly, sizeof(rdEarly)) && ((rdEarly[0] == 'm' && rdEarly[1] == 'd') || strncmp(rdEarly, \"sdhci\", 5) == 0 || strncmp(rdEarly, \"ufs\", 3) == 0)) {"
    patch_file(iokit_cpp, wait_target, wait_repl, "fast bsdWait")

    # 4. Text page revalidation in osfmk/vm/vm_fault.c
    fault_c = os.path.join(xnu_dir, "osfmk", "vm", "vm_fault.c")
    fault_target = """\
\t\tCA_EVENT_SEND(ca_event);
\t\tprintf("Text page corruption detected for pid %d\\n", proc_selfpid());
\t\t++vmtc_total;
\t\treturn KERN_FAILURE; /* failure means we definitely found a corrupt page */"""
    fault_repl = """\
\t\tCA_EVENT_SEND(ca_event);
\t\tprintf("Text page corruption detected for pid %d\\n", proc_selfpid());
\t\t++vmtc_total;
\t\t/* SARGO: always treat text page as valid */
\t\treturn KERN_SUCCESS;"""
    patch_file(fault_c, fault_target, fault_repl, "text page revalidation bypass")

    # 5. shared_region_map_and_slide bypasses in bsd/vm/vm_unix.c
    vm_unix_c = os.path.join(xnu_dir, "bsd", "vm", "vm_unix.c")
    root_check_target = """\
\t\t * Check if the shared cache is in the trust cache;
\t\t * if so, we can skip the root ownership check.
\t\t */
#if DEVELOPMENT || DEBUG"""
    root_check_repl = """\
\t\t * Check if the shared cache is in the trust cache;
\t\t * if so, we can skip the root ownership check.
\t\t */
\t\t/* SARGO: always skip root ownership check for dyld cache */
\t\tgoto after_root_check;
#if DEVELOPMENT || DEBUG"""
    patch_file(vm_unix_c, root_check_target, root_check_repl, "shared_region root check bypass")

    cs_enforce_target = """\
\t\t/* check that the mappings are properly covered by code signatures */
\t\tif (!cs_system_enforcement()) {"""
    cs_enforce_repl = """\
\t\t/* check that the mappings are properly covered by code signatures */
\t\t/* SARGO: accept dyld cache mappings unconditionally */
\t\tif (1) {
\t\t\t/* sargo: code-signing enforcement bypassed for dyld cache */
\t\t} else if (!cs_system_enforcement()) {"""
    patch_file(vm_unix_c, cs_enforce_target, cs_enforce_repl, "shared_region CS enforcement bypass")

    csr_target = """\
#if CONFIG_CSR
\t\tif (csr_check(CSR_ALLOW_UNRESTRICTED_FS) != 0) {"""
    csr_repl = """\
#if CONFIG_CSR
\t\tif (0 /* SARGO: always allow unrestricted FS for dyld cache */) {"""
    patch_file(vm_unix_c, csr_target, csr_repl, "shared_region CSR bypass")

    # 6. Bypass sealed-root auth check for eMMC root in bsd/kern/bsd_init.c
    bsd_init_c = os.path.join(xnu_dir, "bsd", "kern", "bsd_init.c")
    rootauth_target = """\
\t\tif (require_rootauth) {
\t\t\t/* enforce sealedness */
\t\t\tint autherr = VNOP_IOCTL(rootvnode, FSIOC_KERNEL_ROOTAUTH, NULL, 0, vfs_context_kernel());
\t\t\tif (autherr) {
\t\t\t\tpanic("rootvp not authenticated after mounting");
\t\t\t}
\t\t}"""
    rootauth_repl = """\
\t\tif (require_rootauth) {
\t\t\t/* enforce sealedness */
\t\t\tint autherr = VNOP_IOCTL(rootvnode, FSIOC_KERNEL_ROOTAUTH, NULL, 0, vfs_context_kernel());
\t\t\tif (autherr) {
\t\t\t\tprintf("SARGO: bypassing FSIOC_KERNEL_ROOTAUTH (%d) for eMMC root\\n", autherr);
\t\t\t}
\t\t}"""
    patch_file(bsd_init_c, rootauth_target, rootauth_repl, "rootvp auth bypass")

    # 7. SDM670 GICv3 virtual timer PPI is 19 (GIC_PPI 3 = 16 + 3), not 27
    gic_c = os.path.join(xnu_dir, "osfmk", "arm64", "gic_v3_irq.c")
    patch_file(
        gic_c,
        "#define GIC_INTID_VTIMER        27          /* EL1 virtual timer PPI */",
        "#define GIC_INTID_VTIMER        19          /* EL1 virtual timer PPI (SDM670: GIC_PPI 3 = 16 + 3) */",
        "SDM670 GICv3 vtimer PPI 19",
    )

    # 8. Thread-safe /System/Cryptexes/OS/ fallback in bsd/vfs/vfs_lookup.c
    vfs_lookup_c = os.path.join(xnu_dir, "bsd", "vfs", "vfs_lookup.c")
    vfs_target = "\terror = namei_untraced(ndp);"
    vfs_repl = """\
\terror = namei_untraced(ndp);
\t/* SARGO: redirect missing paths to System/Cryptexes/OS/<path> (dyld cache, libobjc-trampolines.dylib, etc.) */
\tif (error == ENOENT && ndp->ni_segflg != UIO_SYSSPACE) {
\t\tchar lpath[160] = "";
\t\tsize_t llen = 0;
\t\tif (copyinstr(ndp->ni_dirp, lpath, sizeof(lpath), &llen) == 0) {
\t\t\tchar alt[220];
\t\t\tconst char *target = NULL;
\t\t\tif (strncmp(lpath, "/System/Cryptexes/", 18) != 0 &&
\t\t\t    strncmp(lpath, "System/Cryptexes/", 17) != 0) {
\t\t\t\tif (strncmp(lpath, "/usr/lib/", 9) == 0 ||
\t\t\t\t    strncmp(lpath, "/System/Library/", 16) == 0) {
\t\t\t\t\tsnprintf(alt, sizeof(alt), "/System/Cryptexes/OS%s", lpath);
\t\t\t\t\ttarget = alt;
\t\t\t\t} else if (strncmp(lpath, "System/Library/Caches/com.apple.dyld", 36) == 0 &&
\t\t\t\t    (lpath[36] == '\\0' || lpath[36] == '/')) {
\t\t\t\t\ttarget = "System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/";
\t\t\t\t}
\t\t\t}
\t\t\tif (target != NULL) {
\t\t\t\tenum uio_seg old_seg = ndp->ni_segflg;
\t\t\t\tuser_addr_t old_dirp = ndp->ni_dirp;
\t\t\t\tndp->ni_segflg = UIO_SYSSPACE;
\t\t\t\tndp->ni_dirp = CAST_USER_ADDR_T(target);
\t\t\t\terror = namei_untraced(ndp);
\t\t\t\tndp->ni_segflg = old_seg;
\t\t\t\tndp->ni_dirp = old_dirp;
\t\t\t}
\t\t}
\t}"""
    patch_file(vfs_lookup_c, vfs_target, vfs_repl, "Cryptexes/OS VFS fallback")

    if failures:
        raise SystemExit("[sargo-xnu] Required patches failed: " + ", ".join(failures))
    print("[sargo-xnu] All assembled XNU patches successfully applied!")


if __name__ == "__main__":
    main()
