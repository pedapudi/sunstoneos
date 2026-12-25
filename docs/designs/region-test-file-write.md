# Design: creating a file in an empty FAT32 volume

Status is **historical**. The standalone `fat32_create` module (`drivers/storage/fat32_create.c`, `include/fat32_create.h`) and its host test (`checks/fat32-create.py`) were never linked into an image and were removed in December 2026. The board instead created `/sunstone-test/sunstone-region-test.bin` (512 MiB) using the general [storage write service](../sd-card.md). Evidence records `region-test-file-write-plan` and `region-test-file-write-host-checks` in [`docs/evidence/region-test-file-write.jsonl`](../evidence/region-test-file-write.jsonl) preserve the archived plan and host results.

## Archived write order and sector fence

`fat32_create` generated 512 MiB (16,384 contiguous clusters) deterministically from the counter-mode SHA-256 stream in `tools/region_test_file.py` and planned writes into an empty root directory in four phases.

1. Contiguous data clusters starting at the first free run from cluster 3 (writable across multiple sessions while unlinked).
2. Cluster chains in both FAT copies sequentially.
3. Long and short (`SUNSTO~1BIN`) root-directory entries (dated 2026-11-02 00:00:00).
4. `FSInfo` free-cluster count and next-free hint.

Every sector write passed `fat32_create_allowed()`, which recomputed permitted sectors from volume geometry without trusting cached plan sector numbers and re-verified free FAT entries and directory slots before writing. For the 62.5 GB card (FAT32 partition starting at sector 32,768, 64 sectors/cluster, 64 reserved sectors, two 14,912-sector FATs, `FSInfo` at 32,769, root cluster 2 at 62,656), allowed writes covered only data sectors 62,720–1,111,295 (clusters 3–16,386), FAT sectors 32,832–32,960 and 47,744–47,872 (129 sectors each), `FSInfo` (32,769), and root cluster 62,656 (64-sector guard), never touching boot sectors, backups, or sectors below 32,768.

## Archived backup and host checks

A read-only pass backed up the 326 metadata sectors (boot, backup boot, `FSInfo`, backup `FSInfo`, both 129-sector FAT prefixes, and the 64-sector root cluster) with a SHA-256 digest that write passes re-verified before mutating media. Host tests on `mkfs.fat` images passed `fsck.fat -n`, digest verification, restore verification, phased-write equivalence, and boundary refusals. The module never ran on a board and did not support subdirectories.
