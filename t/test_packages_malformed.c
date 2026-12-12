#include <stdint.h>
#include <sys/stat.h>

#include "common.h"

/*
 * Malformed PACKAGES.TXT corpus for slapt_parse_packages_txt().
 *
 * The fixtures encode hostile/broken lines: markers without a
 * colon, empty values, bare markers, out-of-range fields. They are
 * built in memory with fmemopen so no data files are needed.
 *
 * Built with ASan+UBSan: several of these segfault or read out of
 * bounds before the parser fixes (neither -ftrapv nor overflow-only
 * UBSan reports them).
 */

static slapt_vector_t *parse_record(const char *record)
{
    FILE *fh = fmemopen((void *)record, strlen(record), "r");
    if (fh == NULL) {
        return NULL;
    }

    slapt_vector_t *pkgs = slapt_parse_packages_txt(fh);
    fclose(fh);
    return pkgs;
}

/* a "PACKAGE MD5" line with no colon must not crash (strpbrk NULL)
 * and must be treated as "md5 not provided". */
START_TEST(test_md5_line_without_colon)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE MD5\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 1);
    ck_assert(((slapt_pkg_t *)pkgs->items[0])->md5[0] == '\0');
    slapt_vector_t_free(pkgs);
}
END_TEST

/* an empty PACKAGE MIRROR value (empty regex capture -> NULL)
 * must not crash and must leave the mirror unset (fillin defaults it
 * to ""). */
START_TEST(test_empty_mirror_value)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE MIRROR: \n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 1);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->mirror, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->location, "./x") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->required, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->conflicts, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->suggests, "") == 0);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* an empty PACKAGE MIRROR value (empty regex capture -> NULL)
 * must not crash and must leave the mirror unset (fillin defaults it
 * to ""). */
START_TEST(test_empty_required_conflicts_suggests_values)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE MIRROR: \n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE REQUIRED:  \n"
        "PACKAGE CONFLICTS:  \n"
        "PACKAGE SUGGESTS:  \n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 1);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->mirror, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->location, "./x") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->required, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->conflicts, "") == 0);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->suggests, "") == 0);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* an empty PACKAGE LOCATION value must not crash; since
 * location is mandatory the package is dropped cleanly. */
START_TEST(test_empty_location_value)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE LOCATION: \n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 0);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* a bare "PACKAGE REQUIRED" marker with no ":  <value>" must not
 * read past the end of the line; it is treated as "not provided". */
START_TEST(test_bare_required_marker)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE REQUIRED\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 1);
    ck_assert(strcmp(((slapt_pkg_t *)pkgs->items[0])->required, "") == 0);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* an out-of-range PRIORITY must not be honored as-is; the
 * package is dropped (the parser's "bad line -> drop package" style). */
START_TEST(test_huge_priority_rejected)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE PRIORITY:  99999999999999999999\n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 0);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* an out-of-range size is clamped to UINT32_MAX (pins behavior;
 * the .pkgdata lround(HUGE_VALF) UB is covered by the UBSan build). */
START_TEST(test_huge_size_clamped)
{
    const char *record =
        "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
        "PACKAGE LOCATION:  ./x\n"
        "PACKAGE SIZE (compressed):  99999999999999999999 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE DESCRIPTION:\n"
        " foo - a test package\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 1);
    ck_assert(((slapt_pkg_t *)pkgs->items[0])->size_c == UINT32_MAX);
    slapt_vector_t_free(pkgs);
}
END_TEST

/* version ordering for numeric parts and build numbers that
 * overflow int. On this libc atoi() wraps rather than clamps, so
 * "2147483647" vs "2147483648" ordered inverted before the
 * slapt_version_num_cmp() fix; the 9999... pair only ordered
 * correctly via the strverscmp() fallback for clamped-equal parts.
 * The build comparison read the dash-prefixed string (atoi("-1")
 * == -1), which masked the inverted branches until the build
 * numbers overflowed int. */
START_TEST(test_version_ordering_overflow_parts)
{
    ck_assert(slapt_pkg_t_cmp_versions("99999999999999999998-x86-1", "99999999999999999999-x86-1") < 0);
    ck_assert(slapt_pkg_t_cmp_versions("99999999999999999999-x86-1", "99999999999999999998-x86-1") > 0);

    ck_assert(slapt_pkg_t_cmp_versions("2147483647-x86-1", "2147483648-x86-1") < 0);
    ck_assert(slapt_pkg_t_cmp_versions("2147483648-x86-1", "2147483647-x86-1") > 0);

    /* build number ordering */
    ck_assert(slapt_pkg_t_cmp_versions("1.0-x86-1", "1.0-x86-2") < 0);
    ck_assert(slapt_pkg_t_cmp_versions("1.0-x86-2", "1.0-x86-1") > 0);
    ck_assert(slapt_pkg_t_cmp_versions("1.0-x86-2147483647", "1.0-x86-2147483648") < 0);

    /* documented: "1rob" and "1" compare equal */
    ck_assert(slapt_pkg_t_cmp_versions("1.0-x86-1rob", "1.0-x86-1") == 0);
}
END_TEST

/* a .pkgdata (package log) with a size that overflows strtof()
 * must not reach lround(HUGE_VALF) (UB); invalid sizes are left
 * unset (0) and warned about, valid ones still parse. Uses a
 * throwaway ROOT so the real /var/log/packages is never touched. */
START_TEST(test_huge_pkgdata_size_unknown)
{
    char log_file[512];
    char log_file2[512];
    snprintf(log_file, sizeof(log_file),
             "/tmp/slapt-malformed-pkgdata-root/var/log/packages/foo-1.0-i486-1.txz");
    snprintf(log_file2, sizeof(log_file2),
             "/tmp/slapt-malformed-pkgdata-root/var/log/packages/bar-1.0-i486-1.txz");

    /* create each ancestor directory (EEXIST is fine) */
    for (char *p = log_file; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(log_file, 0755);
            *p = '/';
        }
    }

    FILE *fh = fopen(log_file, "w");
    ck_assert(fh != NULL);
    fprintf(fh, "PACKAGE NAME:  foo-1.0-i486-1.txz\n"
                "COMPRESSED PACKAGE SIZE:  99999999999999999999 K\n"
                "UNCOMPRESSED PACKAGE SIZE:  200 K\n");
    fclose(fh);

    /* finite but above UINT32_MAX: a different branch into the same warning */
    fh = fopen(log_file2, "w");
    ck_assert(fh != NULL);
    fprintf(fh, "PACKAGE NAME:  bar-1.0-i486-1.txz\n"
                "COMPRESSED PACKAGE SIZE:  9999999999 K\n"
                "UNCOMPRESSED PACKAGE SIZE:  99999999999999999999 K\n");
    fclose(fh);

    setenv("ROOT", "/tmp/slapt-malformed-pkgdata-root", 1);
    slapt_vector_t *pkgs = slapt_get_installed_pkgs();
    unsetenv("ROOT");

    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 2);
    const slapt_pkg_t *foo = NULL;
    const slapt_pkg_t *bar = NULL;
    slapt_vector_t_foreach (const slapt_pkg_t *, p, pkgs) {
        if (strcmp(p->name, "foo") == 0)
            foo = p;
        else
            bar = p;
    }
    ck_assert(foo != NULL && bar != NULL);
    ck_assert(foo->size_c == 0);
    ck_assert(foo->size_u == 200);
    ck_assert(bar->size_c == 0);
    ck_assert(bar->size_u == 0);
    slapt_vector_t_free(pkgs);

    remove(log_file);
    remove(log_file2);
    rmdir("/tmp/slapt-malformed-pkgdata-root/var/log/packages");
    rmdir("/tmp/slapt-malformed-pkgdata-root/var/log");
    rmdir("/tmp/slapt-malformed-pkgdata-root/var");
    rmdir("/tmp/slapt-malformed-pkgdata-root");
}
END_TEST

/* Odd-but-real names from Slackware 15.0 PACKAGES.TXT: plus signs,
 * underscores, _slackNNN version suffixes. */
START_TEST(test_odd_package_names)
{
    const char *record =
        "PACKAGE NAME:  biff+comsat-0.17-x86_64-4.txz\n"
        "PACKAGE LOCATION:  ./slackware64/n\n"
        "PACKAGE SIZE (compressed):  12 K\n"
        "PACKAGE SIZE (uncompressed):  60 K\n"
        "PACKAGE MD5:  11111111111111111111111111111111\n"
        "PACKAGE DESCRIPTION:\n"
        "biff+comsat: test\n"
        "\n"
        "PACKAGE NAME:  QtAV-20210414_305e5404-x86_64-1.txz\n"
        "PACKAGE LOCATION:  ./slackware64/l\n"
        "PACKAGE SIZE (compressed):  900 K\n"
        "PACKAGE SIZE (uncompressed):  3860 K\n"
        "PACKAGE MD5:  22222222222222222222222222222222\n"
        "PACKAGE DESCRIPTION:\n"
        "QtAV: test\n"
        "\n"
        "PACKAGE NAME:  aaa_glibc-solibs-2.33-x86_64-5.txz\n"
        "PACKAGE LOCATION:  ./slackware64/a\n"
        "PACKAGE SIZE (compressed):  2648 K\n"
        "PACKAGE SIZE (uncompressed):  14110 K\n"
        "PACKAGE MD5:  33333333333333333333333333333333\n"
        "PACKAGE DESCRIPTION:\n"
        "aaa_glibc-solibs: test\n"
        "\n"
        "PACKAGE NAME:  llvm-22.1.3-x86_64-1_slack15.0.txz\n"
        "PACKAGE LOCATION:  ./extra\n"
        "PACKAGE SIZE (compressed):  3000 K\n"
        "PACKAGE SIZE (uncompressed):  10000 K\n"
        "PACKAGE MD5:  44444444444444444444444444444444\n"
        "PACKAGE DESCRIPTION:\n"
        "llvm: test\n"
        "\n"
        "PACKAGE NAME:  aspell-de_alt-2.1_1-x86_64-5.txz\n"
        "PACKAGE LOCATION:  ./extra/aspell-word-lists\n"
        "PACKAGE SIZE (compressed):  300 K\n"
        "PACKAGE SIZE (uncompressed):  1000 K\n"
        "PACKAGE MD5:  55555555555555555555555555555555\n"
        "PACKAGE DESCRIPTION:\n"
        "aspell-de_alt: test\n"
        "\n"
        "PACKAGE NAME:  kernel-huge-6.12.121-x86_64-1.txz\n"
        "PACKAGE LOCATION:  ./slackware64/kernels\n"
        "PACKAGE SIZE (compressed):  100 K\n"
        "PACKAGE SIZE (uncompressed):  200 K\n"
        "PACKAGE MD5:  66666666666666666666666666666666\n"
        "PACKAGE DESCRIPTION:\n"
        "kernel-huge: test\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert(pkgs->size == 6);

    static const struct {
        const char *name;
        const char *version;
    } expected[] = {
        { "biff+comsat", "0.17-x86_64-4" },
        { "QtAV", "20210414_305e5404-x86_64-1" },
        { "aaa_glibc-solibs", "2.33-x86_64-5" },
        { "llvm", "22.1.3-x86_64-1_slack15.0" },
        { "aspell-de_alt", "2.1_1-x86_64-5" },
        { "kernel-huge", "6.12.121-x86_64-1" },
    };

    slapt_vector_t_foreach (slapt_pkg_t *, pkg, pkgs) {
        bool found = false;
        for (size_t i = 0; i < sizeof expected / sizeof expected[0]; i++) {
            if (strcmp(pkg->name, expected[i].name) == 0) {
                found = true;
                ck_assert_msg(strcmp(pkg->version, expected[i].version) == 0,
                    "version mismatch for %s: got %s, want %s",
                    pkg->name, pkg->version, expected[i].version);
                break;
            }
        }
        ck_assert_msg(found, "unexpected package name: %s", pkg->name);
    }

    const char *checksums =
        "11111111111111111111111111111111  ./slackware64/n/biff+comsat-0.17-x86_64-4.txz\n"
        "22222222222222222222222222222222  ./slackware64/l/QtAV-20210414_305e5404-x86_64-1.txz\n"
        "33333333333333333333333333333333  ./slackware64/a/aaa_glibc-solibs-2.33-x86_64-5.txz\n"
        "44444444444444444444444444444444  ./extra/llvm-22.1.3-x86_64-1_slack15.0.txz\n"
        "55555555555555555555555555555555  ./extra/aspell-word-lists/aspell-de_alt-2.1_1-x86_64-5.txz\n";

    FILE *cksum_fh = fmemopen((void *)checksums, strlen(checksums), "r");
    ck_assert(cksum_fh != NULL);
    slapt_get_md5sums(pkgs, cksum_fh);
    fclose(cksum_fh);

    static const struct {
        const char *name;
        const char *md5;
    } expected_md5[] = {
        { "biff+comsat", "11111111111111111111111111111111" },
        { "QtAV", "22222222222222222222222222222222" },
        { "aaa_glibc-solibs", "33333333333333333333333333333333" },
        { "llvm", "44444444444444444444444444444444" },
        { "aspell-de_alt", "55555555555555555555555555555555" },
        { "kernel-huge", "66666666666666666666666666666666" },
    };

    slapt_vector_t_foreach (slapt_pkg_t *, md5_pkg, pkgs) {
        for (size_t i = 0; i < sizeof expected_md5 / sizeof expected_md5[0]; i++) {
            if (strcmp(md5_pkg->name, expected_md5[i].name) == 0) {
                ck_assert_msg(strcmp(md5_pkg->md5, expected_md5[i].md5) == 0,
                    "md5 mismatch for %s: got %s, want %s",
                    md5_pkg->name, md5_pkg->md5, expected_md5[i].md5);
                break;
            }
        }
    }

    slapt_vector_t_free(pkgs);
}
END_TEST

START_TEST(test_path_traversal_rejected)
{
    const char *record =
        "PACKAGE NAME:  ../../evil-1-2-3.txz\n"
        "PACKAGE LOCATION:  ./slackware64/l\n"
        "PACKAGE SIZE (compressed):  1 K\n"
        "PACKAGE SIZE (uncompressed):  2 K\n"
        "PACKAGE DESCRIPTION:\n"
        "evil: test\n"
        "\n"
        "PACKAGE NAME:  good-1.0/x-86_64-1.txz\n"
        "PACKAGE LOCATION:  ./slackware64/l\n"
        "PACKAGE SIZE (compressed):  1 K\n"
        "PACKAGE SIZE (uncompressed):  2 K\n"
        "PACKAGE DESCRIPTION:\n"
        "good: test\n"
        "\n"
        "PACKAGE NAME:  evilabs-1.0-x86_64-1.txz\n"
        "PACKAGE LOCATION:  /etc\n"
        "PACKAGE SIZE (compressed):  1 K\n"
        "PACKAGE SIZE (uncompressed):  2 K\n"
        "PACKAGE DESCRIPTION:\n"
        "evilabs: test\n"
        "\n"
        "PACKAGE NAME:  good-1.0-x86_64-1.txz\n"
        "PACKAGE LOCATION:  ./slackware64/l\n"
        "PACKAGE SIZE (compressed):  1 K\n"
        "PACKAGE SIZE (uncompressed):  2 K\n"
        "PACKAGE DESCRIPTION:\n"
        "good: test\n"
        "\n";

    slapt_vector_t *pkgs = parse_record(record);
    ck_assert(pkgs != NULL);
    ck_assert_msg(pkgs->size == 1,
        "expected 1 package (traversal name, version, and absolute location rejected), got %u",
        pkgs ? pkgs->size : 0);
    slapt_pkg_t *pkg = pkgs->items[0];
    ck_assert_msg(strcmp(pkg->name, "good") == 0, "name: %s", pkg->name);
    ck_assert_msg(strcmp(pkg->version, "1.0-x86_64-1") == 0, "version: %s", pkg->version);
    slapt_vector_t_free(pkgs);
}
END_TEST

int main(void)
{
    int number_failed;

    Suite *s = suite_create("libslapt-malformed");
    TCase *tc = tcase_create("parse_packages_txt");
    suite_add_tcase(s, tc);

    tcase_add_test(tc, test_md5_line_without_colon);
    tcase_add_test(tc, test_empty_mirror_value);
    tcase_add_test(tc, test_empty_required_conflicts_suggests_values);
    tcase_add_test(tc, test_empty_location_value);
    tcase_add_test(tc, test_bare_required_marker);
    tcase_add_test(tc, test_huge_priority_rejected);
    tcase_add_test(tc, test_huge_size_clamped);
    tcase_add_test(tc, test_huge_pkgdata_size_unknown);
    tcase_add_test(tc, test_version_ordering_overflow_parts);
    tcase_add_test(tc, test_odd_package_names);
    tcase_add_test(tc, test_path_traversal_rejected);

    SRunner *sr = srunner_create(s);
    srunner_run_all(sr, CK_VERBOSE);
    number_failed = srunner_ntests_failed(sr);

    srunner_free(sr);
    return (number_failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
