/*
 * Copyright (C) 2003-2027 Jason Woodward <woodwardj at jaos dot org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Library General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

#include "main.h"
#include <sys/wait.h>

struct slapt_pkg_version_parts {
    char **parts;
    uint32_t count;
};

/* analyze the pkg version hunk by hunk */
static struct slapt_pkg_version_parts *break_down_pkg_version(const char *version);
/* called by slapt_is_required_by */
static void required_by(const slapt_vector_t *avail,
                        const slapt_vector_t *installed_pkgs,
                        slapt_vector_t *pkgs_to_install,
                        slapt_vector_t *pkgs_to_remove,
                        const slapt_pkg_t *pkg,
                        slapt_vector_t *required_by_list);
/* free pkg_version_parts struct */
static void slapt_pkg_t_free_version_parts(struct slapt_pkg_version_parts *parts);
/* uncompress compressed package data */
static FILE *slapt_gunzip_file(const char *file_name, FILE *dest_file);
static bool slapt_pkg_field_has_path_traversal(const char *field);

#ifdef SLAPT_HAS_GPGME
/* check if signature is unauthenticated by "acceptable" reasons */
bool slapt_pkg_sign_is_unauthenticated(slapt_code_t code);
#endif

/* parse the PACKAGES.TXT file */
slapt_vector_t *slapt_get_available_pkgs(const slapt_config_t *global_config)
{
    char *pkg_list_path = slapt_gen_abs_path(global_config->working_dir, SLAPT_PKG_LIST_L);
    FILE *pkg_list_fh = slapt_open_file(pkg_list_path, "r");
    free(pkg_list_path);
    if (pkg_list_fh == NULL) {
        fprintf(stderr, gettext("Perhaps you want to run --update?\n"));
        return slapt_vector_t_init(NULL); /* return an empty list */
    }
    slapt_vector_t *list = slapt_parse_packages_txt(pkg_list_fh);
    fclose(pkg_list_fh);

    /* this is pointless to do if we wrote the data sorted, but this
     ensures upgrades from older, presorting slapt-gets still work
     as expected. */
    slapt_vector_t_sort(list, slapt_pkg_t_qsort_cmp);
    list->sorted = true;

    return list;
}

static bool slapt_pkg_field_has_path_traversal(const char *field)
{
    return (strstr(field, "/") != NULL || strstr(field, "..") != NULL);
}

slapt_vector_t *slapt_parse_packages_txt(FILE *pkg_list_fh)
{
    /* compile our regexen */
    slapt_regex_t *name_regex = slapt_regex_t_init(SLAPT_PKG_NAME_PATTERN);
    if (name_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *mirror_regex = slapt_regex_t_init(SLAPT_PKG_MIRROR_PATTERN);
    if (mirror_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *priority_regex = slapt_regex_t_init(SLAPT_PKG_PRIORITY_PATTERN);
    if (priority_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *location_regex = slapt_regex_t_init(SLAPT_PKG_LOCATION_PATTERN);
    if (location_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *size_c_regex = slapt_regex_t_init(SLAPT_PKG_SIZEC_PATTERN);
    if (size_c_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *size_u_regex = slapt_regex_t_init(SLAPT_PKG_SIZEU_PATTERN);
    if (size_u_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *required_regex = slapt_regex_t_init(SLAPT_PKG_REQUIRED_PATTERN);
    if (required_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *conflicts_regex = slapt_regex_t_init(SLAPT_PKG_CONFLICTS_PATTERN);
    if (conflicts_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *suggests_regex = slapt_regex_t_init(SLAPT_PKG_SUGGESTS_PATTERN);
    if (suggests_regex == NULL) {
        exit(EXIT_FAILURE);
    }

    slapt_vector_t *list = slapt_vector_t_init(slapt_pkg_t_free);

    ssize_t bytes_read;
    size_t getline_len = 0;
    char *getline_buffer = NULL;
    while ((bytes_read = getline(&getline_buffer, &getline_len, pkg_list_fh)) != EOF) {
        slapt_pkg_t *tmp_pkg;

        /* strip the trailing newline */
        if (bytes_read > 0 && getline_buffer[bytes_read - 1] == '\n')
            getline_buffer[bytes_read - 1] = '\0';

        /* pull out package data */
        if (strstr(getline_buffer, "PACKAGE NAME") == NULL)
            continue;

        slapt_regex_t_execute(name_regex, getline_buffer);

        /* skip this line if we didn't find a package name */
        if (name_regex->reg_return != 0) {
            fprintf(stderr, gettext("regex failed on [%s]\n"), getline_buffer);
            continue;
        }
        /* otherwise keep going and parse out the rest of the pkg data */

        tmp_pkg = slapt_pkg_t_init();

        /* pkg name base */
        tmp_pkg->name = slapt_regex_t_extract_match(name_regex, getline_buffer, 1);
        /* pkg version */
        tmp_pkg->version = slapt_regex_t_extract_match(name_regex, getline_buffer, 2);
        /* file extension */
        tmp_pkg->file_ext = slapt_regex_t_extract_match(name_regex, getline_buffer, 3);

        if (tmp_pkg->name == NULL) {
            fprintf(stderr, gettext("regex failed to parse name from [%s]\n"), getline_buffer);
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        if (slapt_pkg_field_has_path_traversal(tmp_pkg->name) ||
            slapt_pkg_field_has_path_traversal(tmp_pkg->version)) {
            fprintf(stderr, gettext("Invalid package name or version: %s\n"), getline_buffer);
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        /* mirror */
        long f_pos = ftell(pkg_list_fh);
        if (getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) {
            slapt_regex_t_execute(mirror_regex, getline_buffer);

            if (mirror_regex->reg_return == 0) {
                tmp_pkg->mirror = slapt_regex_t_extract_match(mirror_regex, getline_buffer, 1);
                if (tmp_pkg->mirror != NULL) {
                    size_t mirror_len = strlen(tmp_pkg->mirror);
                    // make sure we always have a trialing / for URL generation elsewhere
                    if (tmp_pkg->mirror[mirror_len - 1] != '/') {
                        char *fixed_mirror = slapt_malloc(sizeof *fixed_mirror * (mirror_len + 2));
                        fixed_mirror = memcpy(fixed_mirror, tmp_pkg->mirror, mirror_len);
                        fixed_mirror[mirror_len] = '/';
                        fixed_mirror[mirror_len + 1] = '\0';
                        free(tmp_pkg->mirror);
                        tmp_pkg->mirror = fixed_mirror;
                    }
                }
            } else {
                /* mirror isn't provided... rewind one line */
                fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
            }
        }

        /* priority */
        f_pos = ftell(pkg_list_fh);
        if (getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) {
            slapt_regex_t_execute(priority_regex, getline_buffer);

            if (priority_regex->reg_return == 0) {
                char *priority_string = slapt_regex_t_extract_match(priority_regex, getline_buffer, 1);
                if (priority_string != NULL) {
                    unsigned long value = strtoul(priority_string, NULL, 10);
                    if (value > SLAPT_PRIORITY_CUSTOM_PATCH) {
                        fprintf(stderr, gettext("Invalid package priority: %s\n"), priority_string);
                        free(priority_string);
                        slapt_pkg_t_free(tmp_pkg);
                        continue;
                    }
                    tmp_pkg->priority = (uint32_t)value;
                    free(priority_string);
                }
            } else {
                /* priority isn't provided... rewind one line */
                fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
            }
        }

        /* location */
        if ((getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF)) {
            slapt_regex_t_execute(location_regex, getline_buffer);

            if (location_regex->reg_return == 0) {
                tmp_pkg->location = slapt_regex_t_extract_match(location_regex, getline_buffer, 1);
                if (tmp_pkg->location == NULL) {
                    fprintf(stderr, gettext("regexec failed to parse location\n"));
                    slapt_pkg_t_free(tmp_pkg);
                    continue;
                }

#if SLACKWARE_EXTRA_TESTING_PASTURE_WORKAROUND == 1
                /* extra, testing, and pasture support
                  they add in extraneous /extra/, /testing/, or /pasture/ in the
                  PACKAGES.TXT location. this fixes the downloads and md5 checksum
                  matching
                */
                if (strstr(tmp_pkg->location, "./testing/") != NULL) {
                    char *tmp_location = slapt_malloc(sizeof *tmp_location * (strlen(tmp_pkg->location) - 7)); /* ./testing - 2 */
                    tmp_location[0] = '.';
                    tmp_location[1] = '\0';
                    strncat(tmp_location, &tmp_pkg->location[0] + 9, strlen(tmp_pkg->location) - 9); /* ./testing */
                    free(tmp_pkg->location);
                    tmp_pkg->location = tmp_location;
                } else if (strstr(tmp_pkg->location, "./extra/") != NULL) {
                    char *tmp_location = slapt_malloc(sizeof *tmp_location * (strlen(tmp_pkg->location) - 5)); /* ./extra/ - 2 */
                    tmp_location[0] = '.';
                    tmp_location[1] = '\0';
                    strncat(tmp_location, &tmp_pkg->location[0] + 7, strlen(tmp_pkg->location) - 7); /* ./extra */
                    free(tmp_pkg->location);
                    tmp_pkg->location = tmp_location;
                } else if (strstr(tmp_pkg->location, "./pasture") != NULL) {
                    char *tmp_location = slapt_malloc(sizeof *tmp_location * (strlen(tmp_pkg->location) - 7)); /* ./pasture - 2 */
                    tmp_location[0] = '.';
                    tmp_location[1] = '\0';
                    strncat(tmp_location, &tmp_pkg->location[0] + 9, strlen(tmp_pkg->location) - 9); /* ./pasture */
                    free(tmp_pkg->location);
                    tmp_pkg->location = tmp_location;
                }
#endif

                /* checked after the workaround rewrite above, because the
                 * rewrite can re-introduce ".." (e.g. "./pasture." -> "..");
                 * locations are used to build download paths, so an absolute
                 * location or a ".." component escapes the working dir */
                if (tmp_pkg->location[0] == '/' || strstr(tmp_pkg->location, "..") != NULL) {
                    fprintf(stderr, gettext("Invalid package location: %s\n"), tmp_pkg->location);
                    slapt_pkg_t_free(tmp_pkg);
                    continue;
                }

            } else {
                fprintf(stderr, gettext("regexec failed to parse location\n"));
                slapt_pkg_t_free(tmp_pkg);
                continue;
            }
        } else {
            fprintf(stderr, gettext("getline reached EOF attempting to read location\n"));
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        /* size_c */
        if ((getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF)) {
            char *size_c = NULL;

            slapt_regex_t_execute(size_c_regex, getline_buffer);

            if (size_c_regex->reg_return == 0) {
                size_c = slapt_regex_t_extract_match(size_c_regex, getline_buffer, 1);
                tmp_pkg->size_c = (uint32_t)strtoul(size_c, (char **)NULL, 10);
                free(size_c);
            } else {
                fprintf(stderr, gettext("regexec failed to parse size_c\n"));
                slapt_pkg_t_free(tmp_pkg);
                continue;
            }
        } else {
            fprintf(stderr, gettext("getline reached EOF attempting to read size_c\n"));
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        /* size_u */
        if ((getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF)) {
            char *size_u = NULL;

            slapt_regex_t_execute(size_u_regex, getline_buffer);

            if (size_u_regex->reg_return == 0) {
                size_u = slapt_regex_t_extract_match(size_u_regex, getline_buffer, 1);
                tmp_pkg->size_u = (uint32_t)strtoul(size_u, (char **)NULL, 10);
                free(size_u);
            } else {
                fprintf(stderr, gettext("regexec failed to parse size_u\n"));
                slapt_pkg_t_free(tmp_pkg);
                continue;
            }
        } else {
            fprintf(stderr, gettext("getline reached EOF attempting to read size_u\n"));
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        /* required, if provided */
        f_pos = ftell(pkg_list_fh);
        if (getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) {
            slapt_regex_t_execute(required_regex, getline_buffer);

            if (required_regex->reg_return == 0) {
                char *required_string = slapt_regex_t_extract_match(required_regex, getline_buffer, 1);
                if (required_string != NULL) {
                    free(tmp_pkg->required);
                    tmp_pkg->required = required_string;

                    // parse into tmp_pkg->dependencies
                    slapt_vector_t *dep_parts = slapt_parse_delimited_list(tmp_pkg->required, ',');
                    slapt_vector_t_foreach (const char *, dep_part, dep_parts) {
                        slapt_dependency_t *dependency_declaration = slapt_dependency_t_parse_required(dep_part);
                        slapt_vector_t_add(tmp_pkg->dependencies, dependency_declaration);
                    }
                    slapt_vector_t_free(dep_parts);
                }
            } else if (strncmp(getline_buffer, "PACKAGE REQUIRED", sizeof "PACKAGE REQUIRED" - 1) != 0) {
                /* required isn't provided... rewind one line */
                fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
            }
            /* a malformed "PACKAGE REQUIRED" line (no value) is consumed;
             * the field keeps its initialized value */
        }

        /* conflicts, if provided */
        f_pos = ftell(pkg_list_fh);
        if (getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) {
            slapt_regex_t_execute(conflicts_regex, getline_buffer);

            if (conflicts_regex->reg_return == 0) {
                char *conflicts_string = slapt_regex_t_extract_match(conflicts_regex, getline_buffer, 1);
                if (conflicts_string != NULL) {
                    free(tmp_pkg->conflicts);
                    tmp_pkg->conflicts = conflicts_string;
                }
            } else if (strncmp(getline_buffer, "PACKAGE CONFLICTS", sizeof "PACKAGE CONFLICTS" - 1) != 0) {
                /* conflicts isn't provided... rewind one line */
                fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
            }
            /* a malformed "PACKAGE CONFLICTS" line (no value) is consumed;
             * the field keeps its initialized value */
        }

        /* suggests, if provided */
        f_pos = ftell(pkg_list_fh);
        if (getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) {
            slapt_regex_t_execute(suggests_regex, getline_buffer);

            if (suggests_regex->reg_return == 0) {
                char *suggests_string = slapt_regex_t_extract_match(suggests_regex, getline_buffer, 1);
                if (suggests_string != NULL) {
                    free(tmp_pkg->suggests);
                    tmp_pkg->suggests = suggests_string;
                }
            } else if (strncmp(getline_buffer, "PACKAGE SUGGESTS", sizeof "PACKAGE SUGGESTS" - 1) != 0) {
                /* suggests isn't provided... rewind one line */
                fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
            }
            /* a malformed "PACKAGE SUGGESTS" line (no value) is consumed;
             * the field keeps its initialized value */
        }

        /* md5 checksum */
        f_pos = ftell(pkg_list_fh);
        if (((bytes_read = getline(&getline_buffer, &getline_len, pkg_list_fh)) != EOF) && (strstr(getline_buffer, "PACKAGE MD5") != NULL)) {
            char *md5sum;
            char *colon;
            if (bytes_read > 0 && getline_buffer[bytes_read - 1] == '\n')
                getline_buffer[bytes_read - 1] = '\0';
            colon = strpbrk(getline_buffer, ":");
            if (colon != NULL) {
                md5sum = colon + 1;
                while (*md5sum != 0 && isspace(*md5sum)) {
                    md5sum++;
                }
                /* don't overflow the buffer */
                if (strlen(md5sum) > SLAPT_MD5_STR_LEN) {
                    fprintf(stderr, gettext("md5 sum too long\n"));
                    slapt_pkg_t_free(tmp_pkg);
                    continue;
                }

                slapt_strlcpy(tmp_pkg->md5, md5sum, SLAPT_MD5_STR_LEN + 1);
            }
            /* a "PACKAGE MD5" line without a colon is malformed; the line
             * is consumed (md5 stays unset) so the description slot below
             * still reads the description */
        } else {
            /* md5 sum isn't provided... rewind one line */
            fseek(pkg_list_fh, (ftell(pkg_list_fh) - f_pos) * -1, SEEK_CUR);
        }

        /* description */
        if ((getline(&getline_buffer, &getline_len, pkg_list_fh) != EOF) && (strstr(getline_buffer, "PACKAGE DESCRIPTION") != NULL)) {
            while (1) {
                char *tmp_desc = NULL;

                if ((bytes_read = getline(&getline_buffer, &getline_len, pkg_list_fh)) == EOF) {
                    break;
                }

                if (strcmp(getline_buffer, "\n") == 0) {
                    break;
                }

                tmp_desc = realloc(tmp_pkg->description, sizeof *tmp_pkg->description * (strlen(tmp_pkg->description) + (size_t)bytes_read + 1));
                if (tmp_desc == NULL) {
                    break;
                }
                tmp_pkg->description = tmp_desc;
                strncat(tmp_pkg->description, getline_buffer, (size_t)bytes_read);
            }
        } else {
            fprintf(stderr, gettext("error attempting to read pkg description\n"));
            slapt_pkg_t_free(tmp_pkg);
            continue;
        }

        /* fillin details */
        if (tmp_pkg->location == NULL) {
            tmp_pkg->location = slapt_malloc(sizeof *tmp_pkg->location);
            tmp_pkg->location[0] = '\0';
        }
        if (tmp_pkg->description == NULL) {
            tmp_pkg->description = slapt_malloc(sizeof *tmp_pkg->description);
            tmp_pkg->description[0] = '\0';
        }
        if (tmp_pkg->mirror == NULL) {
            tmp_pkg->mirror = slapt_malloc(sizeof *tmp_pkg->mirror);
            tmp_pkg->mirror[0] = '\0';
        }

        slapt_vector_t_add(list, tmp_pkg);
        tmp_pkg = NULL;
    }

    if (getline_buffer)
        free(getline_buffer);

    slapt_regex_t_free(name_regex);
    slapt_regex_t_free(mirror_regex);
    slapt_regex_t_free(priority_regex);
    slapt_regex_t_free(location_regex);
    slapt_regex_t_free(size_c_regex);
    slapt_regex_t_free(size_u_regex);
    slapt_regex_t_free(required_regex);
    slapt_regex_t_free(conflicts_regex);
    slapt_regex_t_free(suggests_regex);

    return list;
}

char *slapt_pkg_t_short_description(const slapt_pkg_t *pkg)
{
    size_t string_size = 0;
    const char *newline = strchr(pkg->description, '\n');
    const size_t prefix_len = strlen(pkg->name) + 2;

    if (newline != NULL) {
        // check our description to make sure it has the package name at least
        const size_t desc_len = strlen(pkg->description);
        const size_t tail_len = strlen(newline);
        if (desc_len >= prefix_len + tail_len) {
            string_size = desc_len - prefix_len - tail_len;
        }
    }

    /* quit now if the description is going to be empty */
    if (string_size < 1)
        return NULL;

    return strndup(pkg->description + prefix_len, string_size);
}

slapt_vector_t *slapt_get_installed_pkgs(void)
{
    slapt_vector_t *list = slapt_vector_t_init(slapt_pkg_t_free);

    DIR *pkg_log_dir;
    char *pkg_log_dirname = slapt_gen_package_log_dir_name();
    if ((pkg_log_dir = opendir(pkg_log_dirname)) == NULL) {
        if (errno)
            perror(pkg_log_dirname);

        free(pkg_log_dirname);
        return list;
    }

    slapt_regex_t *ip_regex = slapt_regex_t_init(SLAPT_PKG_LOG_PATTERN);
    if (ip_regex == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *compressed_size_reg = slapt_regex_t_init(SLAPT_PKG_LOG_SIZEC_PATTERN);
    if (compressed_size_reg == NULL) {
        exit(EXIT_FAILURE);
    }
    slapt_regex_t *uncompressed_size_reg = slapt_regex_t_init(SLAPT_PKG_LOG_SIZEU_PATTERN);
    if (uncompressed_size_reg == NULL) {
        exit(EXIT_FAILURE);
    }

    struct dirent *file;
    while ((file = readdir(pkg_log_dir)) != NULL) {
        slapt_regex_t_execute(ip_regex, file->d_name);

        /* skip if it doesn't match our regex */
        if (ip_regex->reg_return != 0)
            continue;

        slapt_pkg_t *tmp_pkg = slapt_pkg_t_init();

        tmp_pkg->name = slapt_regex_t_extract_match(ip_regex, file->d_name, 1);
        tmp_pkg->version = slapt_regex_t_extract_match(ip_regex, file->d_name, 2);

        tmp_pkg->file_ext = slapt_malloc(sizeof *tmp_pkg->file_ext * 1);
        tmp_pkg->file_ext[0] = '\0';

        /* build the package filename including the package directory */
        const size_t pkg_f_name_len = strlen(pkg_log_dirname) + strlen(file->d_name) + 2;
        char *pkg_f_name = slapt_calloc(pkg_f_name_len, sizeof *pkg_f_name);
        const int written = snprintf(pkg_f_name, pkg_f_name_len, "%s/%s", pkg_log_dirname, file->d_name);
        if (written <= 0 || (size_t)written != (pkg_f_name_len - 1)) {
            fprintf(stderr, "slapt_get_installed_pkgs error for %s\n", file->d_name);
            free(pkg_f_name);
            exit(EXIT_FAILURE);
        }

        /* open the package log file so that we can mmap it and parse out the package attributes. */
        FILE *pkg_f = slapt_open_file(pkg_f_name, "r");
        if (pkg_f == NULL) {
            free(pkg_f_name);
            exit(EXIT_FAILURE);
        }

        /* used with mmap */
        struct stat stat_buf;
        if (stat(pkg_f_name, &stat_buf) == -1) {
            if (errno)
                perror(pkg_f_name);

            fprintf(stderr, "stat failed: %s\n", pkg_f_name);
            exit(EXIT_FAILURE);
        }

        /* don't mmap empty files */
        size_t pls = 1;
        if ((int)stat_buf.st_size < 1) {
            slapt_pkg_t_free(tmp_pkg);
            fclose(pkg_f);
            continue;
        } else {
            /* only mmap what we need */
            pls = (size_t)stat_buf.st_size;
            static const size_t max_mmap_size = 4096;
            if (pls > max_mmap_size)
                pls = max_mmap_size;
        }

        char *pkg_data = (char *)mmap(0, pls, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(pkg_f), 0);
        if (pkg_data == (void *)-1) {
            if (errno)
                perror(pkg_f_name);

            fprintf(stderr, "mmap failed: %s\n", pkg_f_name);
            exit(EXIT_FAILURE);
        }

        fclose(pkg_f);

        /* add \0 for strlen to work */
        pkg_data[pls - 1] = '\0';

        /* pull out compressed size */
        slapt_regex_t_execute(compressed_size_reg, pkg_data);
        if (compressed_size_reg->reg_return == 0) {
            char *size_c = slapt_regex_t_extract_match(compressed_size_reg, pkg_data, 1);
            char *unit = slapt_regex_t_extract_match(compressed_size_reg, pkg_data, 2);
            double c = strtof(size_c, (char **)NULL);
            if (isfinite(c)) {
                if (strcasecmp(unit, "M") == 0)
                    c *= 1024;
                else if (strcasecmp(unit, "G") == 0)
                    c *= 1048576;
            }
            if (isfinite(c) && c <= UINT32_MAX) {
                tmp_pkg->size_c = (uint32_t)lround(c);
            } else {
                /* invalid size: leave it unset (0) */
                size_t shown = SIZE_MAX;
                if (isfinite(c) && c < (double)(SIZE_MAX >> 1))
                    shown = (size_t)c;
                fprintf(stderr, "invalid compressed size: %zu\n", shown);
            }
            free(size_c);
            free(unit);
        }

        /* pull out uncompressed size */
        slapt_regex_t_execute(uncompressed_size_reg, pkg_data);
        if (uncompressed_size_reg->reg_return == 0) {
            char *size_u = slapt_regex_t_extract_match(uncompressed_size_reg, pkg_data, 1);
            char *unit = slapt_regex_t_extract_match(uncompressed_size_reg, pkg_data, 2);
            double u = strtof(size_u, (char **)NULL);
            if (isfinite(u)) {
                if (strcasecmp(unit, "M") == 0)
                    u *= 1024;
                else if (strcasecmp(unit, "G") == 0)
                    u *= 1048576;
            }
            if (isfinite(u) && u <= UINT32_MAX) {
                tmp_pkg->size_u = (uint32_t)lround(u);
            } else {
                /* invalid size: leave it unset (0) */
                size_t shown = SIZE_MAX;
                if (isfinite(u) && u < (double)(SIZE_MAX >> 1))
                    shown = (size_t)u;
                fprintf(stderr, "invalid uncompressed size: %zu\n", shown);
            }
            free(size_u);
            free(unit);
        }

        /* Ignore the location for installed packages */
        if (strstr(pkg_data, "PACKAGE DESCRIPTION") != NULL) {
            char *desc_p = strstr(pkg_data, "PACKAGE DESCRIPTION");
            char *nl = strchr(desc_p, '\n');
            char *filelist_p = NULL;

            if (nl != NULL)
                desc_p = ++nl;

            filelist_p = strstr(desc_p, "FILE LIST");
            if (filelist_p != NULL) {
                char *tmp_desc = NULL;
                const size_t len = strlen(desc_p) - strlen(filelist_p) + 1;

                tmp_desc = realloc(tmp_pkg->description, sizeof *tmp_pkg->description * len);
                if (tmp_desc != NULL) {
                    tmp_pkg->description = tmp_desc;
                    slapt_strlcpy(tmp_pkg->description, desc_p, len);
                }

            } else {
                char *tmp_desc = NULL;
                const size_t len = strlen(desc_p) + 1;

                tmp_desc = realloc(tmp_pkg->description, sizeof *tmp_pkg->description * len);
                if (tmp_desc != NULL) {
                    tmp_pkg->description = tmp_desc;
                    slapt_strlcpy(tmp_pkg->description, desc_p, len);
                }
            }
        }

        /* munmap now that we are done */
        if (munmap(pkg_data, pls) == -1) {
            if (errno)
                perror(pkg_f_name);

            fprintf(stderr, "munmap failed: %s\n", pkg_f_name);
            exit(EXIT_FAILURE);
        }

        /* fillin details */
        if (tmp_pkg->location == NULL) {
            tmp_pkg->location = slapt_malloc(sizeof *tmp_pkg->location);
            tmp_pkg->location[0] = '\0';
        }
        if (tmp_pkg->description == NULL) {
            tmp_pkg->description = slapt_malloc(sizeof *tmp_pkg->description);
            tmp_pkg->description[0] = '\0';
        }
        if (tmp_pkg->mirror == NULL) {
            tmp_pkg->mirror = slapt_malloc(sizeof *tmp_pkg->mirror);
            tmp_pkg->mirror[0] = '\0';
        }

        /* mark as installed */
        tmp_pkg->installed = true;

        slapt_vector_t_add(list, tmp_pkg);
        tmp_pkg = NULL;
        free(pkg_f_name);

    } /* end while */
    closedir(pkg_log_dir);
    free(pkg_log_dirname);
    slapt_regex_t_free(ip_regex);
    slapt_regex_t_free(compressed_size_reg);
    slapt_regex_t_free(uncompressed_size_reg);

    slapt_vector_t_sort(list, slapt_pkg_t_qsort_cmp);

    return list;
}

/*
static int by_name(const void *pkg, const void *name){
    slapt_pkg_t *p = *(slapt_pkg_t **)pkg;
    char *cname = *(char **)name;
    return strcmp(p->name, cname);
}
*/
static int by_details(const void *a, const void *b)
{
    return slapt_pkg_t_qsort_cmp(&a, &b);
}

/* lookup newest package from pkg_list */
slapt_pkg_t *slapt_get_newest_pkg(const slapt_vector_t *pkg_list, const char *pkg_name)
{
    slapt_pkg_t *found = NULL;
    slapt_vector_t *matches = slapt_vector_t_search(pkg_list, by_details, &(slapt_pkg_t){.name = (char *)pkg_name});
    if (!matches) {
        return found;
    }
    slapt_vector_t_foreach (slapt_pkg_t *, pkg, matches) {
        if (strcmp(pkg->name, pkg_name) != 0)
            continue;
        if ((found == NULL) || (slapt_pkg_t_cmp(found, pkg) < 0))
            found = pkg;
    }
    slapt_vector_t_free(matches);
    return found;
}

slapt_pkg_t *slapt_get_exact_pkg(const slapt_vector_t *list, const char *name, const char *version)
{
    const int idx = slapt_vector_t_index_of(list, by_details, &(slapt_pkg_t){.name = (char *)name, .version = (char *)version});
    if (idx > -1) {
        return list->items[idx];
    }
    return NULL;
}

/* execute a package management tool via fork/exec, bypassing the shell */
static int slapt_exec_pkg_tool(const char *prog, char *const argv[])
{
    pid_t pid = fork();

    if (pid < 0) {
        /* fork failed */
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* child: exec the tool */
        execvp(prog, argv);
        /* execvp only returns on error */
        fprintf(stderr, "Failed to exec %s: %s\n", prog, strerror(errno));
        _exit(EXIT_FAILURE);
    }

    /* parent: wait for child */
    int status = 0;
    int wait_r = 0;
    do {
        wait_r = waitpid(pid, &status, 0);
    } while (wait_r == -1 && errno == EINTR);

    if (wait_r == -1) {
        fprintf(stderr, "waitpid failed: %s\n", strerror(errno));
        return -1;
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        fprintf(stderr, "killed by signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return -1;
}

int slapt_install_pkg(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    char *pkg_file_name = slapt_gen_pkg_file_name(global_config, pkg);

    char *const argv[] = {
        (char *)SLAPT_INSTALL_CMD,
        pkg_file_name,
        NULL
    };

    const int cmd_return = slapt_exec_pkg_tool(SLAPT_INSTALL_CMD, argv);
    if (cmd_return != 0) {
        char cmd_str[1024];
        snprintf(cmd_str, sizeof(cmd_str), "%s %s", SLAPT_INSTALL_CMD, pkg_file_name);
        printf(gettext("Failed to execute command: [%s]\n"), cmd_str);
        free(pkg_file_name);
        return -1;
    }
    free(pkg_file_name);
    return 0;
}

int slapt_upgrade_pkg(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    char *pkg_file_name = slapt_gen_pkg_file_name(global_config, pkg);

    char *const argv[] = {
        (char *)SLAPT_UPGRADE_CMD,
        (char *)SLAPT_UPGRADE_REINSTALL_ARG,
        pkg_file_name,
        NULL
    };

    const int cmd_return = slapt_exec_pkg_tool(SLAPT_UPGRADE_CMD, argv);
    if (cmd_return != 0) {
        char cmd_str[1024];
        snprintf(cmd_str, sizeof(cmd_str), "%s %s %s",
               SLAPT_UPGRADE_CMD, SLAPT_UPGRADE_REINSTALL_ARG, pkg_file_name);
        printf(gettext("Failed to execute command: [%s]\n"), cmd_str);
        free(pkg_file_name);
        return -1;
    }
    free(pkg_file_name);
    return 0;
}

int slapt_remove_pkg(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    // used for symmetry with other commands and in case we need it in the future
    (void)global_config;

    size_t len = strlen(pkg->name) + strlen(pkg->version) + 2;
    char *pkg_identifier = slapt_malloc(len);
    (void)snprintf(pkg_identifier, len, "%s-%s", pkg->name, pkg->version);

    char *const argv[] = {
        (char *)SLAPT_REMOVE_CMD,
        pkg_identifier,
        NULL
    };

    const int cmd_return = slapt_exec_pkg_tool(SLAPT_REMOVE_CMD, argv);
    if (cmd_return != 0) {
        char cmd_str[1024];
        snprintf(cmd_str, sizeof(cmd_str), "%s %s", SLAPT_REMOVE_CMD, pkg_identifier);
        printf(gettext("Failed to execute command: [%s]\n"), cmd_str);
        free(pkg_identifier);
        return -1;
    }
    free(pkg_identifier);
    return 0;
}

void slapt_pkg_t_free(void *p)
{
    slapt_pkg_t *pkg = p;

    if (pkg->required != NULL)
        free(pkg->required);

    if (pkg->conflicts != NULL)
        free(pkg->conflicts);

    if (pkg->suggests != NULL)
        free(pkg->suggests);

    if (pkg->name != NULL)
        free(pkg->name);

    if (pkg->file_ext != NULL)
        free(pkg->file_ext);

    if (pkg->version != NULL)
        free(pkg->version);

    if (pkg->mirror != NULL)
        free(pkg->mirror);

    if (pkg->location != NULL)
        free(pkg->location);

    if (pkg->description != NULL)
        free(pkg->description);

    slapt_vector_t_free(pkg->dependencies);

    free(pkg);
}

bool slapt_is_excluded(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    if (global_config->ignore_excludes)
        return false;

    /* maybe EXCLUDE= isn't defined in our rc? */
    if (!global_config->exclude_list->size)
        return false;

    slapt_vector_t_foreach (const char *, exclude, global_config->exclude_list) {
        slapt_regex_t *exclude_reg = NULL;

        /* return if its an exact match */
        if ((strncmp(exclude, pkg->name, strlen(pkg->name)) == 0))
            return true;

        /* this regex has to be init'd and free'd within the loop b/c the regex is pulled from the exclude list */
        if ((exclude_reg = slapt_regex_t_init(exclude)) == NULL) {
            continue;
        }

        slapt_regex_t_execute(exclude_reg, pkg->name);
        const int name_reg_ret = exclude_reg->reg_return;

        slapt_regex_t_execute(exclude_reg, pkg->version);
        const int version_reg_ret = exclude_reg->reg_return;

        slapt_regex_t_execute(exclude_reg, pkg->location);
        const int location_reg_ret = exclude_reg->reg_return;

        slapt_regex_t_free(exclude_reg);

        if (name_reg_ret == 0 || version_reg_ret == 0 || location_reg_ret == 0) {
            return true;
        }
    }

    return false;
}

void slapt_get_md5sums(const slapt_vector_t *pkgs, FILE *checksum_file)
{
    slapt_vector_t_foreach (slapt_pkg_t *, pkg_to_clear, pkgs) {
        pkg_to_clear->md5[0] = '\0';
    }

    slapt_regex_t *md5sum_regex = NULL;
    if ((md5sum_regex = slapt_regex_t_init(SLAPT_MD5SUM_REGEX)) == NULL) {
        exit(EXIT_FAILURE);
    }

    ssize_t getline_read;
    size_t getline_len = 0;
    char *getline_buffer = NULL;
    while ((getline_read = getline(&getline_buffer, &getline_len, checksum_file)) != EOF) {
        if (
            (strstr(getline_buffer, ".tgz") == NULL) &&
            (strstr(getline_buffer, ".tlz") == NULL) &&
            (strstr(getline_buffer, ".txz") == NULL) &&
            (strstr(getline_buffer, ".ikg") == NULL) &&
            (strstr(getline_buffer, ".tbz") == NULL))
            continue;
        if (strstr(getline_buffer, ".asc") != NULL)
            continue;

        slapt_regex_t_execute(md5sum_regex, getline_buffer);

        if (md5sum_regex->reg_return == 0) {
            char *sum, *location, *name, *version;

            /* md5 sum */
            sum = slapt_regex_t_extract_match(md5sum_regex, getline_buffer, 1);
            /* location/directory */
            location = slapt_regex_t_extract_match(md5sum_regex, getline_buffer, 2);
            /* pkg name */
            name = slapt_regex_t_extract_match(md5sum_regex, getline_buffer, 3);
            /* pkg version */
            version = slapt_regex_t_extract_match(md5sum_regex, getline_buffer, 4);

            /* see if we can match up name, version, and location */
            slapt_vector_t_foreach (slapt_pkg_t *, pkg, pkgs) {
                if ((strcmp(pkg->name, name) == 0) && (slapt_pkg_t_cmp_versions(pkg->version, version) == 0) && (strcmp(pkg->location, location) == 0)) {
                    slapt_strlcpy(pkg->md5, sum, SLAPT_MD5_STR_LEN + 1);
                    break;
                }
            }

            free(sum);
            free(name);
            free(version);
            free(location);
        }
    }

    if (getline_buffer)
        free(getline_buffer);

    slapt_regex_t_free(md5sum_regex);
    rewind(checksum_file);

    return;
}

static void slapt_pkg_t_free_version_parts(struct slapt_pkg_version_parts *parts)
{
    for (uint32_t i = 0; i < parts->count; i++) {
        free(parts->parts[i]);
    }
    free(parts->parts);
    free(parts);
}

static int checked_version_cmp(const char *a, const char *b)
{
    errno = 0;
    const unsigned long long a_value = strtoull(a, NULL, 10);
    const bool a_is_in_range = (errno != ERANGE);
    errno = 0;
    const unsigned long long b_value = strtoull(b, NULL, 10);
    const bool b_is_in_range = (errno != ERANGE);

    if (a_is_in_range && b_is_in_range) {
        if (a_value < b_value)
            return -1;
        if (a_value > b_value)
            return 1;
        return 0;
    }

    /* one or both exceed uint64: compare digit counts, then lexically */
    while (*a == '0' && isdigit((unsigned char)a[1]))
        a++;
    while (*b == '0' && isdigit((unsigned char)b[1]))
        b++;
    const char *a_end = a;
    while (isdigit((unsigned char)*a_end))
        a_end++;
    const char *b_end = b;
    while (isdigit((unsigned char)*b_end))
        b_end++;
    const size_t a_digits = (size_t)(a_end - a);
    const size_t b_digits = (size_t)(b_end - b);
    if (a_digits < b_digits)
        return -1;
    if (a_digits > b_digits)
        return 1;
    return strncmp(a, b, a_digits);
}

int slapt_pkg_t_cmp(const slapt_pkg_t *a, const slapt_pkg_t *b)
{
    const int greater = 1, lesser = -1, equal = 0;

    /* if either of the two packages is installed, we look for the same version to bail out early if possible */
    if (a->installed || b->installed)
        if (strcasecmp(a->version, b->version) == 0)
            return equal;

    /* check the priorities */
    if (a->priority > b->priority)
        return greater;
    else if (a->priority < b->priority)
        return lesser;

    return slapt_pkg_t_cmp_versions(a->version, b->version);
}

int slapt_pkg_t_cmp_versions(const char *a, const char *b)
{
    const int greater = 1, lesser = -1, equal = 0;

    /* bail out early if possible */
    if (strcasecmp(a, b) == 0) {
        return equal;
    }

    struct slapt_pkg_version_parts *a_parts = break_down_pkg_version(a);
    struct slapt_pkg_version_parts *b_parts = break_down_pkg_version(b);

    uint32_t position = 0;
    while (position < a_parts->count && position < b_parts->count) {
        if (strcasecmp(a_parts->parts[position], b_parts->parts[position]) != 0) {
            const int part_cmp = checked_version_cmp(a_parts->parts[position], b_parts->parts[position]);

            /* if the integer value of the version part is the same and the # of version parts is the same (fixes 3.8.1p1-i486-1 to 3.8p1-i486-1) */
            if ((part_cmp == 0) && (a_parts->count == b_parts->count)) {
                if (strverscmp(a_parts->parts[position], b_parts->parts[position]) < 0) {
                    slapt_pkg_t_free_version_parts(a_parts);
                    slapt_pkg_t_free_version_parts(b_parts);
                    return lesser;
                }
                if (strverscmp(a_parts->parts[position], b_parts->parts[position]) > 0) {
                    slapt_pkg_t_free_version_parts(a_parts);
                    slapt_pkg_t_free_version_parts(b_parts);
                    return greater;
                }
            }

            if (part_cmp < 0) {
                slapt_pkg_t_free_version_parts(a_parts);
                slapt_pkg_t_free_version_parts(b_parts);
                return lesser;
            }

            if (part_cmp > 0) {
                slapt_pkg_t_free_version_parts(a_parts);
                slapt_pkg_t_free_version_parts(b_parts);
                return greater;
            }
        }
        ++position;
    }

    /*
    if we got this far, we know that some or all of the version
    parts are equal in both packages.  If pkg-a has 3 version parts
    and pkg-b has 2, then we assume pkg-a to be greater.
    */
    if (a_parts->count != b_parts->count) {
        if (a_parts->count > b_parts->count) {
            slapt_pkg_t_free_version_parts(a_parts);
            slapt_pkg_t_free_version_parts(b_parts);
            return greater;
        } else {
            slapt_pkg_t_free_version_parts(a_parts);
            slapt_pkg_t_free_version_parts(b_parts);
            return lesser;
        }
    }

    slapt_pkg_t_free_version_parts(a_parts);
    slapt_pkg_t_free_version_parts(b_parts);

    /*
    Now we check to see that the version follows the standard slackware
    convention.  If it does, we will compare the build portions.
    */
    /* make sure the packages have at least two separators */
    if ((index(a, '-') != rindex(a, '-')) && (index(b, '-') != rindex(b, '-'))) {
        char *a_build, *b_build;

        /* pointer to build portions */
        a_build = rindex(a, '-');
        b_build = rindex(b, '-');

        if (a_build != NULL && b_build != NULL) {
            /* they are equal if the leading integer values are equal */
            /* for instance, "1rob" and "1" will be equal */
            if (checked_version_cmp(a_build + 1, b_build + 1) == 0) {
/* prefer our architecture in x86/x86_64 multilib settings */
#if defined(__x86_64__)
                if ((strcmp(a_build, b_build) == 0) && (strcmp(a, b) != 0) && (strstr(a, "-x86_64") != NULL && (strstr(b, "-x86_64-") == NULL)))
                    return greater;
                if ((strcmp(a_build, b_build) == 0) && (strcmp(a, b) != 0) && (strstr(a, "-x86_64") == NULL && (strstr(b, "-x86_64-") != NULL)))
                    return lesser;
#elif defined(__i386__)
                if ((strcmp(a_build, b_build) == 0) && (strcmp(a, b) != 0) && (strstr(a, "-x86_64") == NULL && (strstr(b, "-x86_64-") != NULL)))
                    return greater;
                if ((strcmp(a_build, b_build) == 0) && (strcmp(a, b) != 0) && (strstr(a, "-x86_64") != NULL && (strstr(b, "-x86_64-") == NULL)))
                    return lesser;
#endif
                return equal;
            }

            if (checked_version_cmp(a_build + 1, b_build + 1) < 0)
                return lesser;

            return greater;
        }
    }

    /*
    If both have the same # of version parts, non-standard version convention,
    then we fall back on strverscmp.
    */
    if (strchr(a, '-') == NULL && strchr(b, '-') == NULL)
        return strverscmp(a, b);

    return equal;
}

static struct slapt_pkg_version_parts *break_down_pkg_version(const char *version)
{
    struct slapt_pkg_version_parts *pvp = slapt_malloc(sizeof *pvp);
    pvp->parts = slapt_malloc(sizeof *pvp->parts);
    pvp->count = 0;

    size_t sv_size = 0;
    const char *pointer;
    char *short_version;
    /* generate a short version, leave out arch and release */
    if ((pointer = strchr(version, '-')) == NULL) {
        sv_size = strlen(version) + 1;
        short_version = slapt_malloc(sizeof *short_version * sv_size);
        memcpy(short_version, version, sv_size);
        short_version[sv_size - 1] = '\0';
    } else {
        sv_size = (strlen(version) - strlen(pointer) + 1);
        short_version = slapt_malloc(sizeof *short_version * sv_size);
        memcpy(short_version, version, sv_size);
        short_version[sv_size - 1] = '\0';
        pointer = NULL;
    }

    size_t pos = 0;
    while (pos < (sv_size - 1)) {
        char **tmp;

        tmp = realloc(pvp->parts, sizeof *pvp->parts * (pvp->count + 1));
        if (tmp == NULL) {
            fprintf(stderr, gettext("Failed to realloc %s\n"), "pvp->parts");
            exit(EXIT_FAILURE);
        }
        pvp->parts = tmp;

        /* check for . as a seperator */
        if ((pointer = strchr(short_version + pos, '.')) != NULL) {
            const size_t b_count = (strlen(short_version + pos) - strlen(pointer) + 1);
            pvp->parts[pvp->count] = slapt_malloc(sizeof *pvp->parts[pvp->count] * b_count);

            memcpy(pvp->parts[pvp->count], short_version + pos, b_count - 1);
            pvp->parts[pvp->count][b_count - 1] = '\0';
            ++pvp->count;
            pointer = NULL;
            pos += b_count;
            /* check for _ as a seperator */
        } else if ((pointer = strchr(short_version + pos, '_')) != NULL) {
            const size_t b_count = (strlen(short_version + pos) - strlen(pointer) + 1);
            pvp->parts[pvp->count] = slapt_malloc(sizeof *pvp->parts[pvp->count] * b_count);

            memcpy(pvp->parts[pvp->count], short_version + pos, b_count - 1);
            pvp->parts[pvp->count][b_count - 1] = '\0';
            ++pvp->count;
            pointer = NULL;
            pos += b_count;
            /* must be the end of the string */
        } else {
            const size_t b_count = (strlen(short_version + pos) + 1);
            pvp->parts[pvp->count] = slapt_malloc(sizeof *pvp->parts[pvp->count] * b_count);

            memcpy(pvp->parts[pvp->count], short_version + pos, b_count - 1);
            pvp->parts[pvp->count][b_count - 1] = '\0';
            ++pvp->count;
            pos += b_count;
        }
    }

    free(short_version);
    return pvp;
}

void slapt_write_pkg_data(const char *source_url, FILE *d_file, const slapt_vector_t *pkgs)
{
    slapt_vector_t_foreach (const slapt_pkg_t *, pkg, pkgs) {
        fprintf(d_file, "PACKAGE NAME:  %s-%s%s\n", pkg->name, pkg->version, pkg->file_ext);
        if (pkg->mirror != NULL && strlen(pkg->mirror) > 0) {
            fprintf(d_file, "PACKAGE MIRROR:  %s\n", pkg->mirror);
        } else {
            if (source_url)
                fprintf(d_file, "PACKAGE MIRROR:  %s\n", source_url);
            else
                fprintf(d_file, "PACKAGE MIRROR:  \n");
        }
        fprintf(d_file, "PACKAGE PRIORITY:  %u\n", pkg->priority);
        fprintf(d_file, "PACKAGE LOCATION:  %s\n", pkg->location);
        fprintf(d_file, "PACKAGE SIZE (compressed):  %u K\n", pkg->size_c);
        fprintf(d_file, "PACKAGE SIZE (uncompressed):  %u K\n", pkg->size_u);
        fprintf(d_file, "PACKAGE REQUIRED:  %s\n", pkg->required);
        fprintf(d_file, "PACKAGE CONFLICTS:  %s\n", pkg->conflicts);
        fprintf(d_file, "PACKAGE SUGGESTS:  %s\n", pkg->suggests);
        fprintf(d_file, "PACKAGE MD5SUM:  %s\n", pkg->md5);
        fprintf(d_file, "PACKAGE DESCRIPTION:\n");
        /* do we have to make up an empty description? */
        if (strlen(pkg->description) < strlen(pkg->name)) {
            fprintf(d_file, "%s: no description\n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n", pkg->name);
            fprintf(d_file, "%s: \n\n", pkg->name);
        } else {
            fprintf(d_file, "%s\n", pkg->description);
        }
    }
}

slapt_vector_t *slapt_search_pkg_list(const slapt_vector_t *list, const char *pattern)
{
    slapt_vector_t *matches = slapt_vector_t_init(NULL);

    slapt_regex_t *search_regex = slapt_regex_t_init(pattern);
    if (search_regex == NULL) {
        return matches;
    }

    slapt_vector_t_foreach (slapt_pkg_t *, pkg, list) {
        if (strcmp(pkg->name, pattern) == 0) {
            slapt_vector_t_add(matches, pkg);
            continue;
        }

        slapt_regex_t_execute(search_regex, pkg->name);
        const int name_r = search_regex->reg_return;

        slapt_regex_t_execute(search_regex, pkg->version);
        const int version_r = search_regex->reg_return;

        int desc_r = -1;
        if (pkg->description != NULL) {
            slapt_regex_t_execute(search_regex, pkg->description);
            desc_r = search_regex->reg_return;
        }

        int loc_r = -1;
        if (pkg->location != NULL) {
            slapt_regex_t_execute(search_regex, pkg->location);
            loc_r = search_regex->reg_return;
        }

        /* search pkg name, pkg description, pkg location */
        if (name_r == 0 || version_r == 0 || desc_r == 0 || loc_r == 0) {
            slapt_vector_t_add(matches, pkg);
        }
    }
    slapt_regex_t_free(search_regex);

    return matches;
}

slapt_vector_t *slapt_filter_pkg_list(const slapt_vector_t *list, slapt_pkg_filter_t filter, const void *const data)
{
    slapt_vector_t *filtered = slapt_vector_t_init(NULL);
    slapt_vector_t_foreach (slapt_pkg_t *, pkg, list) {
        if (filter(data, pkg)) {
            slapt_vector_t_add(filtered, pkg);
        }
    }
    return filtered;
}

static slapt_pkg_t *resolve_dep(const slapt_dependency_t *dep_declaration, const slapt_vector_t *installed, const slapt_vector_t *available)
{
    slapt_pkg_t *found = NULL;
    /* try installed packages first */
    if (installed != NULL) {
        slapt_pkg_t *ipkg = slapt_get_newest_pkg(installed, dep_declaration->name);
        if (ipkg != NULL) {
            if (dep_declaration->op == DEP_OP_ANY) {
                return ipkg;
            }
            const int cmp = slapt_pkg_t_cmp_versions(ipkg->version, dep_declaration->version);
            if ((cmp == 0) && (dep_declaration->op == DEP_OP_EQ || dep_declaration->op == DEP_OP_GTE || dep_declaration->op == DEP_OP_LTE)) {
                return ipkg;
            }
            if ((cmp > 0) && (dep_declaration->op == DEP_OP_GT)) {
                return ipkg;
            }
            if ((cmp < 0) && (dep_declaration->op == DEP_OP_LT)) {
                return ipkg;
            }
        }
    }

    /* now look externally */
    if (available != NULL) {
        slapt_pkg_t *apkg = slapt_get_newest_pkg(available, dep_declaration->name);
        if (apkg != NULL) {
            if (dep_declaration->op == DEP_OP_ANY) {
                return apkg;
            }
            const int cmp = slapt_pkg_t_cmp_versions(apkg->version, dep_declaration->version);
            if ((cmp == 0) && (dep_declaration->op == DEP_OP_EQ || dep_declaration->op == DEP_OP_GTE || dep_declaration->op == DEP_OP_LTE)) {
                return apkg;
            }
            if ((cmp > 0) && (dep_declaration->op == DEP_OP_GT || dep_declaration->op == DEP_OP_GTE)) {
                return apkg;
            }
            if ((cmp < 0) && (dep_declaration->op == DEP_OP_LT || dep_declaration->op == DEP_OP_LTE)) {
                return apkg;
            }
        }

        slapt_vector_t *all = slapt_vector_t_search(available, by_details, &(slapt_pkg_t){.name = (char *)dep_declaration->name});
        slapt_vector_t_foreach (slapt_pkg_t *, candidate, all) {
            if (dep_declaration->op == DEP_OP_ANY) {
                found = candidate;
                break;
            }
            const int cmp = slapt_pkg_t_cmp_versions(candidate->version, dep_declaration->version);
            if ((cmp == 0) && (dep_declaration->op == DEP_OP_EQ || dep_declaration->op == DEP_OP_GTE || dep_declaration->op == DEP_OP_LTE)) {
                found = candidate;
                break;
            }
            if ((cmp > 0) && (dep_declaration->op == DEP_OP_GT || dep_declaration->op == DEP_OP_GTE)) {
                found = candidate;
                break;
            }
            if ((cmp < 0) && (dep_declaration->op == DEP_OP_LT || dep_declaration->op == DEP_OP_LTE)) {
                found = candidate;
                break;
            }
        }
        slapt_vector_t_free(all);
    }
    return found;
}

/* lookup dependencies for pkg */
int slapt_get_pkg_dependencies(const slapt_config_t *global_config,
                               const slapt_vector_t *avail_pkgs,
                               const slapt_vector_t *installed_pkgs,
                               const slapt_pkg_t *pkg,
                               slapt_vector_t *deps,
                               slapt_vector_t *conflict_err,
                               slapt_vector_t *missing_err)
{
    if (deps == NULL)
        deps = slapt_vector_t_init(NULL);

    if (conflict_err == NULL)
        conflict_err = slapt_vector_t_init(slapt_pkg_err_t_free);

    if (missing_err == NULL)
        missing_err = slapt_vector_t_init(slapt_pkg_err_t_free);

    /* don't go any further if the required member is empty or disable_dep_check is set */
    if (global_config->disable_dep_check || pkg->dependencies->size == 0)
        return 0;

    slapt_vector_t_foreach (const slapt_dependency_t *, dep_declaration, pkg->dependencies) {
        if (dep_declaration->op == DEP_OP_OR) {
            // look through alternatives until we either find an installed one or an available one */
            slapt_pkg_t *ipkg = NULL;
            slapt_vector_t_foreach (const slapt_dependency_t *, installed_alt_dep, dep_declaration->alternatives) {
                ipkg = resolve_dep(installed_alt_dep, installed_pkgs, NULL);
                if (ipkg != NULL) {
                    break;
                }
            }
            if (ipkg != NULL) {
                continue;
            }

            slapt_pkg_t *apkg = NULL;
            slapt_vector_t_foreach (const slapt_dependency_t *, alt_dep, dep_declaration->alternatives) {
                apkg = resolve_dep(alt_dep, NULL, avail_pkgs);
                if (apkg != NULL) {
                    /* if this pkg is excluded */
                    if ((slapt_is_excluded(global_config, apkg)) && !global_config->ignore_dep) {
                        slapt_pkg_err_t *err = slapt_pkg_err_t_init(strdup(pkg->name), strdup(apkg->name));
                        slapt_vector_t_add(conflict_err, err);
                        return -1;
                    }
                    if ((slapt_get_newest_pkg(deps, apkg->name) != NULL))
                        continue;

                    if (!apkg->installed) {
                        slapt_vector_t_add(deps, apkg);
                        const int rv = slapt_get_pkg_dependencies(global_config, avail_pkgs, installed_pkgs, apkg, deps, conflict_err, missing_err);
                        if (rv != 0)
                            return rv;
                        slapt_vector_t_remove(deps, apkg);
                        slapt_vector_t_add(deps, apkg);
                    }
                    break;
                }
            }
            if (apkg != NULL) {
                continue;
            }

            slapt_vector_t_foreach (const slapt_dependency_t *, no_such_alt_dep, dep_declaration->alternatives) {
                slapt_pkg_err_t *err = slapt_pkg_err_t_init(strdup(pkg->name), strdup(no_such_alt_dep->name));
                slapt_vector_t_add(missing_err, err);
            }
            return -1;

        } else {
            slapt_pkg_t *dep_pkg = resolve_dep(dep_declaration, installed_pkgs, avail_pkgs);
            if (dep_pkg != NULL) {
                /* if this pkg is excluded */
                if ((slapt_is_excluded(global_config, dep_pkg)) && !global_config->ignore_dep) {
                    slapt_pkg_err_t *err = slapt_pkg_err_t_init(strdup(pkg->name), strdup(dep_pkg->name));
                    slapt_vector_t_add(conflict_err, err);
                    return -1;
                }
                if ((slapt_get_newest_pkg(deps, dep_pkg->name) != NULL))
                    continue;

                if (!dep_pkg->installed) {
                    slapt_vector_t_add(deps, dep_pkg);
                    const int rv = slapt_get_pkg_dependencies(global_config, avail_pkgs, installed_pkgs, dep_pkg, deps, conflict_err, missing_err);
                    if (rv != 0)
                        return rv;
                    slapt_vector_t_remove(deps, dep_pkg);
                    slapt_vector_t_add(deps, dep_pkg);
                }
                continue;
            }

            slapt_pkg_err_t *err = slapt_pkg_err_t_init(strdup(pkg->name), strdup(dep_declaration->name));
            slapt_vector_t_add(missing_err, err);
            return -1;
        }
    }

    return 0;
}

/* lookup conflicts for package */
slapt_vector_t *slapt_get_pkg_conflicts(const slapt_vector_t *avail_pkgs, const slapt_vector_t *installed_pkgs, const slapt_pkg_t *pkg)
{
    slapt_vector_t *conflicts = slapt_vector_t_init(NULL);
    if (!pkg->conflicts) {
        return conflicts;
    }

    slapt_vector_t *conflict_parts = slapt_parse_delimited_list(pkg->conflicts, ',');
    if (conflict_parts->size == 0) {
        slapt_vector_t_free(conflict_parts);
        return conflicts;
    }

    slapt_vector_t_foreach (const char *, conflict_decl, conflict_parts) {
        slapt_dependency_t *conflict_dep = slapt_dependency_t_parse_required(conflict_decl);
        if (conflict_dep->op == DEP_OP_OR) {
            slapt_vector_t_foreach (const slapt_dependency_t *, conflict_or, conflict_dep->alternatives) {
                slapt_pkg_t *conflicted_pkg = resolve_dep(conflict_or, installed_pkgs, avail_pkgs);
                if (conflicted_pkg != NULL) {
                    slapt_vector_t_add(conflicts, conflicted_pkg);
                }
            }
        } else {
            slapt_pkg_t *conflicted_pkg = resolve_dep(conflict_dep, installed_pkgs, avail_pkgs);
            if (conflicted_pkg != NULL) {
                slapt_vector_t_add(conflicts, conflicted_pkg);
            }
        }
        slapt_dependency_t_free(conflict_dep);
    }
    slapt_vector_t_free(conflict_parts);

    return conflicts;
}

slapt_vector_t *slapt_is_required_by(const slapt_config_t *global_config,
                                     const slapt_vector_t *avail,
                                     const slapt_vector_t *installed_pkgs,
                                     slapt_vector_t *pkgs_to_install,
                                     slapt_vector_t *pkgs_to_remove,
                                     const slapt_pkg_t *pkg)
{
    slapt_vector_t *required_by_list = slapt_vector_t_init(NULL);

    /* don't go any further if disable_dep_check is set */
    if (global_config->disable_dep_check)
        return required_by_list;

    required_by(avail, installed_pkgs, pkgs_to_install, pkgs_to_remove, pkg, required_by_list);

    return required_by_list;
}

static void required_by(const slapt_vector_t *avail,
                        const slapt_vector_t *installed_pkgs,
                        slapt_vector_t *pkgs_to_install,
                        slapt_vector_t *pkgs_to_remove,
                        const slapt_pkg_t *pkg,
                        slapt_vector_t *required_by_list)
{
    /* Note this is super naive because we have no dependency information
       serialized with installed packages... so we have to traverse the current
       available packages that declare they depend on the given package... with
       a slightly fuzzy lookup that ignores version information.
    */
    slapt_vector_t_foreach (slapt_pkg_t *, avail_pkg, avail) {
        // avoid work
        if (avail_pkg->dependencies->size == 0) {
            continue;
        }
        if (strstr(avail_pkg->required, pkg->name) == NULL) {
            continue;
        }

        if (strcmp(avail_pkg->name, pkg->name) == 0) {
            continue;
        }

        // skip if already processed
        if (slapt_get_newest_pkg(required_by_list, avail_pkg->name) != NULL) {
            continue;
        }
        // only care about the newest version
        const slapt_pkg_t *newest_avail_pkg = slapt_get_newest_pkg(avail, avail_pkg->name);
        if (newest_avail_pkg != NULL && (slapt_pkg_t_cmp_versions(avail_pkg->version, newest_avail_pkg->version) < 0)) {
            continue;
        }

        slapt_vector_t_foreach (slapt_dependency_t *, dep, avail_pkg->dependencies) {
            slapt_dependency_t *found = NULL;
            if (dep->op == DEP_OP_OR) {
                /* alternatives have special handling... we need to check that all alternatives
                   are not scheduled to remove and either installed or scheduled to install */
                bool has_alternative = false;
                slapt_vector_t_foreach (slapt_dependency_t *, alt_dep, dep->alternatives) {
                    if (slapt_get_newest_pkg(pkgs_to_remove, alt_dep->name) == NULL) {
                        const slapt_pkg_t *installed_dep = resolve_dep(alt_dep, installed_pkgs, NULL);
                        if (installed_dep != NULL) {
                            has_alternative = true;
                        } else if (slapt_get_newest_pkg(pkgs_to_install, alt_dep->name) != NULL) {
                            has_alternative = true;
                        }
                    }

                    if (strcmp(alt_dep->name, pkg->name) == 0) {
                        found = alt_dep;
                    }
                }
                if (has_alternative && found) {
                    found = NULL;
                }
            } else {
                if (strcmp(dep->name, pkg->name) == 0) {
                    found = dep;
                }
            }
            if (found == NULL) {
                continue;
            }

            // at least check it is reasonable
            const slapt_pkg_t *dep_pkg = resolve_dep(found, installed_pkgs, avail);
            if (dep_pkg == NULL) {
                continue;
            }

            slapt_vector_t_add(required_by_list, avail_pkg);
            required_by(avail, installed_pkgs, pkgs_to_install, pkgs_to_remove, avail_pkg, required_by_list);
            break;
        }
    }
}

slapt_pkg_t *slapt_get_pkg_by_details(const slapt_vector_t *list, const char *name, const char *version, const char *location)
{
    const int idx = slapt_vector_t_index_of(list, by_details, &(slapt_pkg_t){.name = (char *)name, .version = (char *)version, .location = (char *)location});
    if (idx > -1) {
        return list->items[idx];
    }
    return NULL;
}

/* update package data from mirror url */
int slapt_update_pkg_cache(const slapt_config_t *global_config)
{
    bool source_dl_failed = false;
    slapt_vector_t *new_pkgs = slapt_vector_t_init(slapt_pkg_t_free);

    /* go through each package source and download the meta data */
    slapt_vector_t_foreach (const slapt_source_t *, source, global_config->sources) {
        bool compressed = false;
        const char *source_url = source->url;
        slapt_priority_t source_priority = source->priority;

        if (source->disabled)
            continue;

        /* download our SLAPT_PKG_LIST */
        printf(gettext("Retrieving package data [%s]..."), source_url);

        slapt_vector_t *available_pkgs = slapt_get_pkg_source_packages(global_config, source_url, &compressed);
        if (available_pkgs == NULL) {
            source_dl_failed = true;
            continue;
        }

        /* download SLAPT_PATCHES_LIST */
        printf(gettext("Retrieving patch list [%s]..."), source_url);

        slapt_vector_t *patch_pkgs = slapt_get_pkg_source_patches(global_config, source_url, &compressed);

        /* download checksum file */
        printf(gettext("Retrieving checksum list [%s]..."), source_url);
        FILE *tmp_checksum_f = slapt_get_pkg_source_checksums(global_config, source_url, &compressed);

#ifdef SLAPT_HAS_GPGME
        printf(gettext("Retrieving checksum signature [%s]..."), source_url);
        FILE *tmp_signature_f = slapt_get_pkg_source_checksums_signature(global_config, source_url, &compressed);
        FILE *tmp_checksum_to_verify_f = NULL;

        /* if we downloaded the compressed checksums, open it raw (w/o gunzipping) */
        if (compressed) {
            char *filename = slapt_gen_filename_from_url(global_config, source_url, SLAPT_CHECKSUM_FILE_GZ);
            tmp_checksum_to_verify_f = slapt_open_file(filename, "r");
            free(filename);
        } else {
            tmp_checksum_to_verify_f = tmp_checksum_f;
        }

        if (tmp_signature_f != NULL && tmp_checksum_to_verify_f != NULL) {
            slapt_code_t verified = SLAPT_CHECKSUMS_NOT_VERIFIED;
            printf(gettext("Verifying checksum signature [%s]..."), source_url);
            verified = slapt_gpg_verify_checksums(tmp_checksum_to_verify_f, tmp_signature_f);
            if (verified == SLAPT_CHECKSUMS_VERIFIED) {
                printf("%s\n", gettext("Verified"));
            } else if (verified == SLAPT_CHECKSUMS_MISSING_KEY) {
                printf("%s\n", gettext("No key for verification"));
            } else if ((global_config->gpgme_allow_unauth) && (slapt_pkg_sign_is_unauthenticated(verified))) {
                printf("%s%s\n", slapt_strerror(verified), gettext(", but accepted as an exception"));
            } else {
                printf("%s\n", gettext(slapt_strerror(verified)));
                source_dl_failed = true;
                fclose(tmp_checksum_f);
                tmp_checksum_f = NULL;
            }
        }

        if (tmp_signature_f)
            fclose(tmp_signature_f);

        /* if we opened the raw gzipped checksums, close it here */
        if (compressed) {
            fclose(tmp_checksum_to_verify_f);
        } else {
            if (tmp_checksum_f)
                rewind(tmp_checksum_f);
        }
#endif

        if (!source_dl_failed) {
            printf(gettext("Retrieving ChangeLog.txt [%s]..."), source_url);
            slapt_get_pkg_source_changelog(global_config, source_url, &compressed);
        }

        if (tmp_checksum_f != NULL) {
            /* now map md5 checksums to packages */
            printf(gettext("Reading Package Lists..."));

            slapt_get_md5sums(available_pkgs, tmp_checksum_f);

            slapt_vector_t_foreach (slapt_pkg_t *, p, available_pkgs) {
                size_t mirror_len = 0;

                /* honor the mirror if it was set in the PACKAGES.TXT */
                if (p->mirror == NULL || (mirror_len = strlen(p->mirror)) == 0) {
                    if (mirror_len == 0)
                        free(p->mirror);

                    p->mirror = strdup(source_url);
                }

                /* set the priority of the package based on the source */
                p->priority = source_priority;

                slapt_vector_t_add(new_pkgs, p);
            }
            available_pkgs->free_function = NULL;

            if (patch_pkgs) {
                slapt_get_md5sums(patch_pkgs, tmp_checksum_f);
                slapt_vector_t_foreach (slapt_pkg_t *, patch_pkg, patch_pkgs) {
                    size_t mirror_len = 0;

                    /* honor the mirror if it was set in the PACKAGES.TXT */
                    if (patch_pkg->mirror == NULL || (mirror_len = strlen(patch_pkg->mirror)) == 0) {
                        if (mirror_len == 0)
                            free(patch_pkg->mirror);

                        patch_pkg->mirror = strdup(source_url);
                    }

                    /* set the priority of the package based on the source, plus 1 for the patch priority */
                    if (global_config->use_priority)
                        patch_pkg->priority = source_priority + 1;
                    else
                        patch_pkg->priority = source_priority;

                    slapt_vector_t_add(new_pkgs, patch_pkg);
                }
                patch_pkgs->free_function = NULL;
            }

            printf(gettext("Done\n"));

            fclose(tmp_checksum_f);
        } else {
            source_dl_failed = true;
        }

        slapt_vector_t_free(available_pkgs);
        slapt_vector_t_free(patch_pkgs);
    } /* end for loop */

    /* if all our downloads where a success, write to SLAPT_PKG_LIST_L */
    if (!source_dl_failed) {
        slapt_vector_t_sort(new_pkgs, slapt_pkg_t_qsort_cmp);

        char *pkg_list_path = slapt_gen_abs_path(global_config->working_dir, SLAPT_PKG_LIST_L);
        FILE *pkg_list_fh = slapt_open_file(pkg_list_path, "w+");
        free(pkg_list_path);
        if (pkg_list_fh == NULL) {
            exit(EXIT_FAILURE);
        }
        slapt_write_pkg_data(NULL, pkg_list_fh, new_pkgs);
        fclose(pkg_list_fh);

    } else {
        printf(gettext("Sources failed to download, correct sources and rerun --update\n"));
    }

    slapt_vector_t_free(new_pkgs);

    return source_dl_failed;
}

#ifdef SLAPT_HAS_GPGME
bool slapt_pkg_sign_is_unauthenticated(slapt_code_t code)
{
    switch (code) {
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_KEY_REVOKED:
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_KEY_EXPIRED:
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_SIG_EXPIRED:
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_CRL_MISSING:
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_CRL_TOO_OLD:
    case SLAPT_CHECKSUMS_NOT_VERIFIED_GPGME_BAD_POLICY:
        return true;
    default:
        break;
    }

    return false;
}
#endif

slapt_pkg_t *slapt_pkg_t_init(void)
{
    slapt_pkg_t *pkg;

    pkg = slapt_malloc(sizeof *pkg);

    pkg->size_c = 0;
    pkg->size_u = 0;

    pkg->name = NULL;
    pkg->version = NULL;
    pkg->mirror = NULL;
    pkg->location = NULL;
    pkg->file_ext = NULL;

    pkg->description = slapt_malloc(sizeof *pkg->description);
    pkg->description[0] = '\0';

    pkg->required = slapt_malloc(sizeof *pkg->required);
    pkg->required[0] = '\0';

    pkg->conflicts = slapt_malloc(sizeof *pkg->conflicts);
    pkg->conflicts[0] = '\0';

    pkg->suggests = slapt_malloc(sizeof *pkg->suggests);
    pkg->suggests[0] = '\0';

    pkg->md5[0] = '\0';

    pkg->priority = SLAPT_PRIORITY_DEFAULT;

    pkg->installed = false;

    pkg->dependencies = slapt_vector_t_init(slapt_dependency_t_free);

    return pkg;
}

/* generate the package file name */
char *slapt_gen_pkg_file_name(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    /* build the file name */
    const size_t file_name_len = strlen(global_config->working_dir) + strlen(pkg->location) + strlen(pkg->name) + strlen(pkg->version) + strlen(pkg->file_ext) + 4;
    char *file_name = slapt_calloc(file_name_len, sizeof *file_name);
    if (snprintf(file_name, file_name_len, "%s/%s/%s-%s%s", global_config->working_dir, pkg->location, pkg->name, pkg->version, pkg->file_ext) != (int)(file_name_len - 1)) {
        fprintf(stderr, "slapt_gen_pkg_file_name error for %s\n", pkg->name);
        exit(EXIT_FAILURE);
    }

    return file_name;
}

/* generate the download url for a package */
char *slapt_pkg_t_url(const slapt_pkg_t *pkg)
{
    /* build the file name */
    char *file_name = slapt_pkg_t_string(pkg);

    const char *location = pkg->location + strspn(pkg->location, "./");

    const size_t mirror_len = strlen(pkg->mirror);
    const size_t location_len = strlen(location);
    const size_t file_len = strlen(file_name);

    /* build the url */
    char *url = NULL;
    if (location_len == 0 || (location[location_len - 1] == '/')) {
        const size_t url_len = mirror_len + location_len + file_len + 1;
        url = slapt_calloc(url_len, sizeof *url);
        if (snprintf(url, url_len, "%s%s%s", pkg->mirror, location, file_name) != (int)(url_len - 1)) {
            fprintf(stderr, "slapt_pkg_t_url error for %s\n", pkg->name);
            exit(EXIT_FAILURE);
        }
    } else {
        const size_t url_len = mirror_len + location_len + file_len + 2;
        url = slapt_calloc(url_len, sizeof *url);
        if (snprintf(url, url_len, "%s%s/%s", pkg->mirror, location, file_name) != (int)(url_len - 1)) {
            fprintf(stderr, "slapt_pkg_t_url error for %s\n", pkg->name);
            exit(EXIT_FAILURE);
        }
    }

    free(file_name);
    return url;
}

/* find out the pkg file size (post download) */
size_t slapt_get_pkg_file_size(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    /* build the file name */
    char *file_name = slapt_gen_pkg_file_name(global_config, pkg);

    struct stat file_stat;
    size_t file_size = 0;
    if (stat(file_name, &file_stat) == 0) {
        file_size = (size_t)file_stat.st_size;
    }
    free(file_name);

    return file_size;
}

/* package is already downloaded and cached, md5sum if applicable is ok */
slapt_code_t slapt_verify_downloaded_pkg(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    /*
    size_t file_size = 0;
    check the file size first so we don't run an md5 checksum
    on an incomplete file

    XXX 2009-04-27 XXX
    This has become increasingly less reliable, especially with
    recent changes in how the size is calculated when generating
    the PACKAGES.TXT... we do not really lose a lot by not checking
    since we are validating the checksum anyway.

    file_size = slapt_get_pkg_file_size(global_config,pkg);
    if ((uint32_t)(file_size/1024) != pkg->size_c) {
        return SLAPT_DOWNLOAD_INCOMPLETE;
    }
    */

    /* if not checking the md5 checksum and the size is non-zero, assume its good */
    if (global_config->no_md5_check) {
        if (slapt_get_pkg_file_size(global_config, pkg) == 0) {
            return SLAPT_DOWNLOAD_INCOMPLETE;
        }
        return SLAPT_OK;
    }

    /* check to see that we actually have an md5 checksum */
    if (strcmp(pkg->md5, "") == 0) {
        return SLAPT_MD5_CHECKSUM_MISSING;
    }

    /* build the file name */
    char *file_name = slapt_gen_pkg_file_name(global_config, pkg);

    /* return if we can't open the file */
    FILE *fh_test = fopen(file_name, "rb");
    free(file_name);
    if (fh_test == NULL) {
        return SLAPT_DOWNLOAD_INCOMPLETE;
    }

    /* generate the md5 checksum */
    char md5sum_f[SLAPT_MD5_STR_LEN + 1];
    slapt_gen_md5_sum_of_file(fh_test, md5sum_f);
    fclose(fh_test);

    /* check to see if the md5sum is correct */
    if (strcmp(md5sum_f, pkg->md5) == 0)
        return SLAPT_OK;

    return SLAPT_MD5_CHECKSUM_MISMATCH;
}

char *slapt_gen_filename_from_url(const slapt_config_t *global_config, const char *url, const char *file)
{
    const size_t filename_len = strlen(url) + strlen(file) + 2;
    char *filename = slapt_calloc(filename_len, sizeof *filename);
    const int written = snprintf(filename, filename_len, ".%s%s", url, file);
    if (written <= 0 || (size_t)written != (filename_len - 1)) {
        fprintf(stderr, "slapt_gen_filename_from_url error for %s\n", url);
        free(filename);
        exit(EXIT_FAILURE);
    }
    char *cleaned = slapt_str_replace_chr(filename, '/', '#');

    /* reject path traversal components */
    char *dup = strdup(cleaned);
    if (!dup) {
        fprintf(stderr, "slapt_gen_filename_from_url strdup failed\n");
        exit(EXIT_FAILURE);
    }

    char *saveptr = NULL;
    const char *tok = strtok_r(dup, "#", &saveptr);
    bool bad = false;
    while (tok) {
        if (strcmp(tok, "..") == 0) {
            bad = true;
            break;
        }
        tok = strtok_r(NULL, "#", &saveptr);
    }
    free(dup);

    if (bad) {
        fprintf(stderr, "slapt_gen_filename_from_url rejected path traversal in %s\n", url);
        exit(EXIT_FAILURE);
    }

    char *abs_path = slapt_gen_abs_path(global_config->working_dir, cleaned);
    free(cleaned);
    free(filename);
    return abs_path;
}

void slapt_purge_old_cached_pkgs(const slapt_config_t *global_config, const char *dir_name, slapt_vector_t *avail_pkgs)
{
    bool local_pkg_list = false;
    slapt_regex_t *cached_pkgs_regex = slapt_regex_t_init(SLAPT_PKG_PARSE_REGEX);
    if (cached_pkgs_regex == NULL) {
        exit(EXIT_FAILURE);
    }

    if (avail_pkgs == NULL) {
        avail_pkgs = slapt_get_available_pkgs(global_config);
        local_pkg_list = true;
    }

    if (dir_name == NULL) {
        dir_name = (char *)global_config->working_dir;
    }

    DIR *dir = opendir(dir_name);
    if (dir == NULL) {
        if (errno)
            perror(dir_name);

        fprintf(stderr, gettext("Failed to opendir %s\n"), dir_name);
        slapt_regex_t_free(cached_pkgs_regex);
        return;
    }

    struct dirent *file;
    while ((file = readdir(dir))) {
        /* make sure we don't have . or .. */
        if ((strcmp(file->d_name, "..")) == 0 || (strcmp(file->d_name, ".") == 0))
            continue;

        /* setup file_stat struct */
        char *full_path = slapt_gen_abs_path(dir_name, file->d_name);
        struct stat file_stat;
        if ((lstat(full_path, &file_stat)) == -1) {
            free(full_path);
            continue;
        }

        /* if its a directory, recurse */
        if (S_ISDIR(file_stat.st_mode)) {
            slapt_purge_old_cached_pkgs(global_config, full_path, avail_pkgs);
            free(full_path);
            continue;
        }

        /* if its a package */
        if (strstr(file->d_name, ".t") != NULL) {
            slapt_regex_t_execute(cached_pkgs_regex, file->d_name);

            /* if our regex matches */
            if (cached_pkgs_regex->reg_return == 0) {
                char *tmp_pkg_name, *tmp_pkg_version;
                slapt_pkg_t *tmp_pkg;

                tmp_pkg_name = slapt_regex_t_extract_match(cached_pkgs_regex, file->d_name, 1);
                tmp_pkg_version = slapt_regex_t_extract_match(cached_pkgs_regex, file->d_name, 2);
                tmp_pkg = slapt_get_exact_pkg(avail_pkgs, tmp_pkg_name, tmp_pkg_version);

                free(tmp_pkg_name);
                free(tmp_pkg_version);

                if (tmp_pkg == NULL) {
                    if (global_config->no_prompt) {
                        if (unlink(full_path) != 0) {
                            perror(full_path);
                        }
                    } else {
                        if (slapt_ask_yes_no(gettext("Delete %s ? [y/N]"), file->d_name) == 1) {
                            if (unlink(full_path) != 0) {
                                perror(full_path);
                            }
                        }
                    }
                }
                tmp_pkg = NULL;
            }
        }
        free(full_path);
    }
    closedir(dir);

    slapt_regex_t_free(cached_pkgs_regex);
    if (local_pkg_list) {
        slapt_vector_t_free(avail_pkgs);
    }
}

slapt_pkg_t *slapt_pkg_t_copy(slapt_pkg_t *dst, const slapt_pkg_t *src)
{
    if (dst == NULL) {
        dst = slapt_malloc(sizeof *dst);
    }
    dst = memcpy(dst, src, sizeof *src);

    if (src->name != NULL)
        dst->name = strndup(src->name, strlen(src->name));

    if (src->version != NULL)
        dst->version = strndup(src->version, strlen(src->version));

    if (src->file_ext != NULL)
        dst->file_ext = strndup(src->file_ext, strlen(src->file_ext));

    if (src->mirror != NULL)
        dst->mirror = strndup(src->mirror, strlen(src->mirror));

    if (src->location != NULL)
        dst->location = strndup(src->location, strlen(src->location));

    if (src->description != NULL)
        dst->description = strndup(src->description, strlen(src->description));

    if (src->suggests != NULL)
        dst->suggests = strndup(src->suggests, strlen(src->suggests));

    if (src->conflicts != NULL)
        dst->conflicts = strndup(src->conflicts, strlen(src->conflicts));

    if (src->required != NULL)
        dst->required = strndup(src->required, strlen(src->required));

    dst->dependencies = slapt_vector_t_init(slapt_dependency_t_free);

    return dst;
}

slapt_pkg_err_t *slapt_pkg_err_t_init(char *pkg, char *err)
{
    slapt_pkg_err_t *e = slapt_malloc(sizeof *e);
    e->pkg = pkg;
    e->error = err;
    return e;
}

void slapt_pkg_err_t_free(void *p)
{
    slapt_pkg_err_t *e = p;

    free(e->pkg);
    free(e->error);
    free(e);
}

/* FIXME this sucks... it needs to check file headers and more */
static FILE *slapt_gunzip_file(const char *file_name, FILE *dest_file)
{
    if (dest_file == NULL) {
        if ((dest_file = tmpfile()) == NULL) {
            exit(EXIT_FAILURE);
        }
    }

    gzFile data = gzopen(file_name, "rb");
    if (data == NULL) {
        exit(EXIT_FAILURE);
    }

    char buffer[SLAPT_MAX_ZLIB_BUFFER];
    while (gzgets(data, buffer, SLAPT_MAX_ZLIB_BUFFER) != Z_NULL) {
        fprintf(dest_file, "%s", buffer);
    }
    gzclose(data);
    rewind(dest_file);

    return dest_file;
}

slapt_vector_t *slapt_get_pkg_source_packages(const slapt_config_t *global_config, const char *url, bool *compressed)
{
    slapt_vector_t *available_pkgs = NULL;
    bool is_interactive = slapt_is_interactive(global_config);

    *compressed = 0;

    /* try gzipped package list */
    char *pkg_head = slapt_head_mirror_data(url, SLAPT_PKG_LIST_GZ);
    if (pkg_head != NULL) {
        char *pkg_filename = slapt_gen_filename_from_url(global_config, url, SLAPT_PKG_LIST_GZ);
        char *pkg_local_head = slapt_read_head_cache(pkg_filename);

        /* is it cached ? */
        if (pkg_local_head != NULL && strcmp(pkg_head, pkg_local_head) == 0) {
            FILE *tmp_pkg_f = tmpfile();
            if (tmp_pkg_f == NULL) {
                exit(EXIT_FAILURE);
            }

            slapt_gunzip_file(pkg_filename, tmp_pkg_f);

            available_pkgs = slapt_parse_packages_txt(tmp_pkg_f);
            fclose(tmp_pkg_f);

            if (available_pkgs == NULL || available_pkgs->size < 1) {
                slapt_clear_head_cache(pkg_filename);
                fprintf(stderr, gettext("Failed to parse package data from %s\n"), pkg_filename);

                if (available_pkgs) {
                    slapt_vector_t_free(available_pkgs);
                }

                free(pkg_filename);
                free(pkg_local_head);
                free(pkg_head);
                return NULL;
            }

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

        } else {
            if (global_config->dl_stats) {
                printf("\n");
            }

            FILE *tmp_pkg_f = slapt_open_file(pkg_filename, "w+b");
            if (tmp_pkg_f == NULL) {
                exit(EXIT_FAILURE);
            }

            /* retrieve the compressed package data */
            const char *err = slapt_get_mirror_data_from_source(tmp_pkg_f, global_config, url, SLAPT_PKG_LIST_GZ);
            if (!err) {
                fclose(tmp_pkg_f);

                FILE *tmp_pkg_uncompressed_f = tmpfile();
                if (tmp_pkg_uncompressed_f == NULL) {
                    exit(EXIT_FAILURE);
                }

                slapt_gunzip_file(pkg_filename, tmp_pkg_uncompressed_f);

                /* parse packages from what we downloaded */
                available_pkgs = slapt_parse_packages_txt(tmp_pkg_uncompressed_f);

                fclose(tmp_pkg_uncompressed_f);

                /* if we can't parse any packages out of this */
                if (available_pkgs == NULL || available_pkgs->size < 1) {
                    slapt_clear_head_cache(pkg_filename);

                    fprintf(stderr, gettext("Failed to parse package data from %s\n"), url);

                    if (available_pkgs)
                        slapt_vector_t_free(available_pkgs);

                    free(pkg_filename);
                    free(pkg_local_head);
                    free(pkg_head);
                    return NULL;
                }

                /* commit the head data for later comparisons */
                slapt_write_head_cache(pkg_head, pkg_filename);

                if (is_interactive)
                    printf(gettext("Done\n"));

            } else {
                fprintf(stderr, gettext("Failed to download: %s\n"), err);
                fclose(tmp_pkg_f);
                slapt_clear_head_cache(pkg_filename);
                free(pkg_filename);
                free(pkg_local_head);
                free(pkg_head);
                return NULL;
            }
        }

        free(pkg_filename);
        free(pkg_local_head);
        free(pkg_head);
        *compressed = 1;

    } else { /* fall back to uncompressed package list */
        char *pkg_filename = slapt_gen_filename_from_url(global_config, url, SLAPT_PKG_LIST);
        char *pkg_local_head = slapt_read_head_cache(pkg_filename);
        /* we go ahead and run the head request, not caring if it failed.
          If the subsequent download fails as well, it will give a nice
          error message of why.
        */
        pkg_head = slapt_head_mirror_data(url, SLAPT_PKG_LIST);

        /* is it cached ? */
        if (pkg_head != NULL && pkg_local_head != NULL && strcmp(pkg_head, pkg_local_head) == 0) {
            FILE *tmp_pkg_f = slapt_open_file(pkg_filename, "r");
            if (tmp_pkg_f == NULL) {
                exit(EXIT_FAILURE);
            }

            available_pkgs = slapt_parse_packages_txt(tmp_pkg_f);
            fclose(tmp_pkg_f);

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

        } else {
            if (global_config->dl_stats) {
                printf("\n");
            }

            FILE *tmp_pkg_f = slapt_open_file(pkg_filename, "w+b");
            if (tmp_pkg_f == NULL) {
                exit(EXIT_FAILURE);
            }

            /* retrieve the uncompressed package data */
            const char *err = slapt_get_mirror_data_from_source(tmp_pkg_f, global_config, url, SLAPT_PKG_LIST);
            if (!err) {
                rewind(tmp_pkg_f); /* make sure we are back at the front of the file */

                /* parse packages from what we downloaded */
                available_pkgs = slapt_parse_packages_txt(tmp_pkg_f);

                /* if we can't parse any packages out of this */
                if (available_pkgs == NULL || available_pkgs->size < 1) {
                    slapt_clear_head_cache(pkg_filename);

                    fprintf(stderr, gettext("Failed to parse package data from %s\n"), url);

                    if (available_pkgs) {
                        slapt_vector_t_free(available_pkgs);
                    }

                    fclose(tmp_pkg_f);
                    free(pkg_filename);
                    free(pkg_local_head);
                    if (pkg_head != NULL) {
                        free(pkg_head);
                    }
                    return NULL;
                }

                /* commit the head data for later comparisons */
                if (pkg_head != NULL) {
                    slapt_write_head_cache(pkg_head, pkg_filename);
                }

                if (is_interactive) {
                    printf(gettext("Done\n"));
                }

            } else {
                fprintf(stderr, gettext("Failed to download: %s\n"), err);
                slapt_clear_head_cache(pkg_filename);
                free(pkg_filename);
                free(pkg_local_head);
                fclose(tmp_pkg_f);
                if (pkg_head != NULL) {
                    free(pkg_head);
                }
                return NULL;
            }

            fclose(tmp_pkg_f);
        }

        free(pkg_filename);
        free(pkg_local_head);
        if (pkg_head != NULL) {
            free(pkg_head);
        }
    }

    return available_pkgs;
}

slapt_vector_t *slapt_get_pkg_source_patches(const slapt_config_t *global_config, const char *url, bool *compressed)
{
    slapt_vector_t *patch_pkgs = NULL;
    bool is_interactive = slapt_is_interactive(global_config);
    *compressed = 0;

    char *patch_head = slapt_head_mirror_data(url, SLAPT_PATCHES_LIST_GZ);
    if (patch_head != NULL) {
        char *patch_filename = slapt_gen_filename_from_url(global_config, url, SLAPT_PATCHES_LIST_GZ);
        char *patch_local_head = slapt_read_head_cache(patch_filename);

        if (patch_local_head != NULL && strcmp(patch_head, patch_local_head) == 0) {
            FILE *tmp_patch_f = tmpfile();
            if (tmp_patch_f == NULL) {
                exit(EXIT_FAILURE);
            }

            slapt_gunzip_file(patch_filename, tmp_patch_f);

            patch_pkgs = slapt_parse_packages_txt(tmp_patch_f);
            fclose(tmp_patch_f);

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

        } else {
            if (global_config->dl_stats)
                printf("\n");

            FILE *tmp_patch_f = slapt_open_file(patch_filename, "w+b");
            if (tmp_patch_f == NULL) {
                exit(1);
            }

            const char *err = slapt_get_mirror_data_from_source(tmp_patch_f, global_config, url, SLAPT_PATCHES_LIST_GZ);
            if (!err) {
                fclose(tmp_patch_f);

                FILE *tmp_patch_uncompressed_f = tmpfile();
                if (tmp_patch_uncompressed_f == NULL) {
                    exit(EXIT_FAILURE);
                }

                slapt_gunzip_file(patch_filename, tmp_patch_uncompressed_f);

                patch_pkgs = slapt_parse_packages_txt(tmp_patch_uncompressed_f);

                if (is_interactive) {
                    printf(gettext("Done\n"));
                }

                if (patch_head != NULL) {
                    slapt_write_head_cache(patch_head, patch_filename);
                }

                fclose(tmp_patch_uncompressed_f);
            } else {
                fprintf(stderr, gettext("Failed to download: %s\n"), err);
                fclose(tmp_patch_f);
                /* we don't care if the patch fails, for example current
                doesn't have patches source_dl_failed = true; */
                slapt_clear_head_cache(patch_filename);
            }

            if (global_config->dl_stats) {
                printf("\n");
            }
        }

        free(patch_local_head);
        free(patch_filename);
        free(patch_head);
        *compressed = 1;

    } else {
        char *patch_filename = slapt_gen_filename_from_url(global_config, url, SLAPT_PATCHES_LIST);
        char *patch_local_head = slapt_read_head_cache(patch_filename);
        /*
        we go ahead and run the head request, not caring if it failed.
        If the subsequent download fails as well, it will give a nice
        error message of why.
        */
        patch_head = slapt_head_mirror_data(url, SLAPT_PATCHES_LIST);

        if (patch_head != NULL && patch_local_head != NULL && strcmp(patch_head, patch_local_head) == 0) {
            FILE *tmp_patch_f = slapt_open_file(patch_filename, "r");
            if (tmp_patch_f == NULL) {
                exit(EXIT_FAILURE);
            }

            patch_pkgs = slapt_parse_packages_txt(tmp_patch_f);

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

            fclose(tmp_patch_f);
        } else {
            if (global_config->dl_stats)
                printf("\n");

            FILE *tmp_patch_f = slapt_open_file(patch_filename, "w+b");
            if (tmp_patch_f == NULL) {
                exit(1);
            }

            const char *err = slapt_get_mirror_data_from_source(tmp_patch_f, global_config, url, SLAPT_PATCHES_LIST);
            if (!err) {
                rewind(tmp_patch_f); /* make sure we are back at the front of the file */
                patch_pkgs = slapt_parse_packages_txt(tmp_patch_f);

                if (is_interactive) {
                    printf(gettext("Done\n"));
                }

                if (patch_head != NULL) {
                    slapt_write_head_cache(patch_head, patch_filename);
                }

            } else {
                /* we don't care if the patch fails, for example current
                  doesn't have patches source_dl_failed = true; */
                slapt_clear_head_cache(patch_filename);

                if (is_interactive) {
                    printf(gettext("Done\n"));
                }
            }

            if (global_config->dl_stats) {
                printf("\n");
            }

            fclose(tmp_patch_f);
        }
        if (patch_head != NULL) {
            free(patch_head);
        }

        free(patch_local_head);
        free(patch_filename);
    }

    return patch_pkgs;
}

FILE *slapt_get_pkg_source_checksums(const slapt_config_t *global_config, const char *url, bool *compressed)
{
    FILE *tmp_checksum_f = NULL;
    bool is_interactive = slapt_is_interactive(global_config);
    *compressed = 0;

    char *checksum_head = slapt_head_mirror_data(url, SLAPT_CHECKSUM_FILE_GZ);
    if (checksum_head != NULL) {
        char *filename = slapt_gen_filename_from_url(global_config, url, SLAPT_CHECKSUM_FILE_GZ);
        char *local_head = slapt_read_head_cache(filename);

        if (local_head != NULL && strcmp(checksum_head, local_head) == 0) {
            if ((tmp_checksum_f = tmpfile()) == NULL) {
                exit(EXIT_FAILURE);
            }

            slapt_gunzip_file(filename, tmp_checksum_f);

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

        } else {
            if (global_config->dl_stats) {
                printf("\n");
            }

            FILE *working_checksum_f = slapt_open_file(filename, "w+b");
            if (working_checksum_f == NULL) {
                exit(EXIT_FAILURE);
            }

            const char *err = slapt_get_mirror_data_from_source(working_checksum_f, global_config, url, SLAPT_CHECKSUM_FILE_GZ);
            if (!err) {
                if (global_config->dl_stats) {
                    printf("\n");
                }
                if (is_interactive) {
                    printf(gettext("Done\n"));
                }

                fclose(working_checksum_f);

                if ((tmp_checksum_f = tmpfile()) == NULL) {
                    exit(EXIT_FAILURE);
                }

                slapt_gunzip_file(filename, tmp_checksum_f);

                /* if all is good, write it */
                if (checksum_head != NULL) {
                    slapt_write_head_cache(checksum_head, filename);
                }

            } else {
                fprintf(stderr, gettext("Failed to download: %s\n"), err);
                slapt_clear_head_cache(filename);
                tmp_checksum_f = working_checksum_f;
                working_checksum_f = NULL;
                free(filename);
                free(local_head);
                fclose(tmp_checksum_f);
                free(checksum_head);
                return NULL;
            }
            /* make sure we are back at the front of the file */
            rewind(tmp_checksum_f);
        }

        free(filename);
        free(local_head);
        free(checksum_head);
        *compressed = 1;

    } else {
        char *filename = slapt_gen_filename_from_url(global_config, url, SLAPT_CHECKSUM_FILE);
        char *local_head = slapt_read_head_cache(filename);
        /*
        we go ahead and run the head request, not caring if it failed.
        If the subsequent download fails as well, it will give a nice
        error message of why.
        */
        checksum_head = slapt_head_mirror_data(url, SLAPT_CHECKSUM_FILE);

        if (checksum_head != NULL && local_head != NULL && strcmp(checksum_head, local_head) == 0) {
            if ((tmp_checksum_f = slapt_open_file(filename, "r")) == NULL) {
                exit(EXIT_FAILURE);
            }

            if (is_interactive) {
                printf(gettext("Cached\n"));
            }

        } else {
            if ((tmp_checksum_f = slapt_open_file(filename, "w+b")) == NULL) {
                exit(EXIT_FAILURE);
            }

            if (global_config->dl_stats) {
                printf("\n");
            }

            const char *err = slapt_get_mirror_data_from_source(tmp_checksum_f, global_config, url, SLAPT_CHECKSUM_FILE);
            if (!err) {
                if (is_interactive) {
                    printf(gettext("Done\n"));
                }

            } else {
                fprintf(stderr, gettext("Failed to download: %s\n"), err);
                slapt_clear_head_cache(filename);
                fclose(tmp_checksum_f);
                free(filename);
                free(local_head);
                if (checksum_head != NULL) {
                    free(checksum_head);
                }
                return NULL;
            }
            /* make sure we are back at the front of the file */
            rewind(tmp_checksum_f);

            /* if all is good, write it */
            if (checksum_head != NULL) {
                slapt_write_head_cache(checksum_head, filename);
            }

            if (global_config->dl_stats) {
                printf("\n");
            }
        }

        free(filename);
        free(local_head);
        if (checksum_head != NULL) {
            free(checksum_head);
        }
    }

    return tmp_checksum_f;
}

bool slapt_get_pkg_source_changelog(const slapt_config_t *global_config, const char *url, bool *compressed)
{
    const char *location_gz = SLAPT_CHANGELOG_FILE_GZ;
    const char *location_uncomp = SLAPT_CHANGELOG_FILE;
    const char *location = location_gz;
    bool is_interactive = slapt_is_interactive(global_config);
    *compressed = 0;

    char *changelog_head = slapt_head_mirror_data(url, location);

    if (changelog_head == NULL) {
        location = location_uncomp;
        changelog_head = slapt_head_mirror_data(url, location);
    } else {
        *compressed = 1;
    }

    if (changelog_head == NULL) {
        if (is_interactive) {
            printf(gettext("Done\n"));
        }
        return true;
    }

    char *filename = slapt_gen_filename_from_url(global_config, url, location);
    char *local_head = slapt_read_head_cache(filename);

    if (local_head != NULL && strcmp(changelog_head, local_head) == 0) {
        if (is_interactive) {
            printf(gettext("Cached\n"));
        }

    } else {
        if (global_config->dl_stats) {
            printf("\n");
        }

        FILE *working_changelog_f = slapt_open_file(filename, "w+b");
        if (working_changelog_f == NULL) {
            exit(EXIT_FAILURE);
        }

        const char *err = slapt_get_mirror_data_from_source(working_changelog_f, global_config, url, location);
        if (!err) {
            if (global_config->dl_stats) {
                printf("\n");
            }
            if (is_interactive) {
                printf(gettext("Done\n"));
            }

            slapt_write_head_cache(changelog_head, filename);

            fclose(working_changelog_f);

            if (strcmp(location, location_gz) == 0) {
                char *uncomp_filename = slapt_gen_filename_from_url(global_config, url, location_uncomp);
                FILE *uncomp_f = slapt_open_file(uncomp_filename, "w+b");
                free(uncomp_filename);

                slapt_gunzip_file(filename, uncomp_f);
                fclose(uncomp_f);
            }

        } else {
            fprintf(stderr, gettext("Failed to download: %s\n"), err);
            slapt_clear_head_cache(filename);
            free(filename);
            free(local_head);
            free(changelog_head);
            return false;
        }
    }
    free(filename);
    free(local_head);
    free(changelog_head);

    return true;
}

char *slapt_pkg_t_clean_description(const slapt_pkg_t *pkg)
{
    const size_t token_len = strlen(pkg->name) + 2;
    char *token = slapt_calloc(token_len, sizeof *token);
    const int written = snprintf(token, token_len, "%s:", pkg->name);
    if (written <= 0 || (size_t)written != (token_len - 1)) {
        fprintf(stderr, "slapt_pkg_t_clean_description error for %s\n", pkg->name);
        free(token);
        exit(EXIT_FAILURE);
    }

    char *p = NULL;
    char *description = strdup(pkg->description);
    while ((p = strstr(description, token)) != NULL) {
        memmove(p, p + strlen(token), strlen(p) - strlen(token) + 1);
    }

    free(token);
    return description;
}

/* retrieve the packages changelog entry, if any.  Returns NULL otherwise */
char *slapt_pkg_t_changelog(const slapt_config_t *global_config, const slapt_pkg_t *pkg)
{
    char *filename = slapt_gen_filename_from_url(global_config, pkg->mirror, SLAPT_CHANGELOG_FILE);

    FILE *working_changelog_f = fopen(filename, "rb");
    if (working_changelog_f == NULL) {
        free(filename);
        return NULL;
    }

    /* used with mmap */
    struct stat stat_buf;
    if (stat(filename, &stat_buf) == -1) {
        if (errno)
            perror(filename);

        fprintf(stderr, "stat failed: %s\n", filename);
        exit(EXIT_FAILURE);
    }

    /* don't mmap empty files */
    if ((int)stat_buf.st_size < 1) {
        free(filename);
        fclose(working_changelog_f);
        return NULL;
    }

    const size_t pls = (size_t)stat_buf.st_size;

    char *pkg_data = (char *)mmap(0, pls, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(working_changelog_f), 0);

    if (pkg_data == (void *)-1) {
        if (errno)
            perror(filename);

        fprintf(stderr, "mmap failed: %s\n", filename);
        exit(EXIT_FAILURE);
    }

    fclose(working_changelog_f);

    /* add \0 for strlen to work */
    pkg_data[pls - 1] = '\0';

    /* search for the entry within the changelog */
    char *pkg_name = slapt_pkg_t_string(pkg);

    char *changelog = NULL, *ptr = NULL;
    if ((ptr = strstr(pkg_data, pkg_name)) != NULL) {
        int finished_parsing = 0;

        ptr += strlen(pkg_name);
        if (ptr[0] == ':')
            ptr++;

        size_t changelog_len = 0;
        while (finished_parsing != 1) {
            char *newline = strchr(ptr, '\n');
            const char *start_ptr = ptr;
            size_t remaining_len = 0;

            if (ptr[0] != '\n' && isblank(ptr[0]) == 0)
                break;

            /* figure out how much to copy in */
            if (newline != NULL) {
                remaining_len = strlen(start_ptr) - strlen(newline);
                ptr = newline + 1; /* skip newline */
            } else {
                remaining_len = strlen(start_ptr);
                finished_parsing = 1;
            }

            char *tmp = realloc(changelog, sizeof *changelog * (changelog_len + remaining_len + 1));
            if (tmp != NULL) {
                changelog = tmp;

                if (changelog_len == 0) {
                    changelog[0] = '\0';
                }

                changelog = strncat(changelog, start_ptr, remaining_len);
                changelog_len += remaining_len;
                changelog[changelog_len] = '\0';
            }
        }
    }
    free(pkg_name);

    /* munmap now that we are done */
    if (munmap(pkg_data, pls) == -1) {
        if (errno)
            perror(filename);

        fprintf(stderr, "munmap failed: %s\n", filename);
        exit(EXIT_FAILURE);
    }
    free(filename);

    return changelog;
}

char *slapt_pkg_t_string(const slapt_pkg_t *pkg)
{
    const size_t pkg_str_len = strlen(pkg->name) + strlen(pkg->version) + strlen(pkg->file_ext) + 2; /* for the - and \0 */

    char *pkg_str = slapt_malloc(sizeof *pkg_str * pkg_str_len);

    if (snprintf(pkg_str, pkg_str_len, "%s-%s%s", pkg->name, pkg->version, pkg->file_ext) != (int)(pkg_str_len - 1)) {
        free(pkg_str);
        return NULL;
    }

    return pkg_str;
}

slapt_vector_t *
slapt_get_obsolete_pkgs(const slapt_config_t *global_config, const slapt_vector_t *avail_pkgs, const slapt_vector_t *installed_pkgs)
{
    slapt_vector_t *obsolete = slapt_vector_t_init(NULL);
    slapt_vector_t *to_install = slapt_vector_t_init(NULL);
    slapt_vector_t *to_remove = slapt_vector_t_init(NULL);

    slapt_vector_t_foreach (slapt_pkg_t *, p, installed_pkgs) {
        if (slapt_is_excluded(global_config, p))
            continue;

        /* if we can't find the installed package in our available pkg list, it must be obsolete */
        if (slapt_get_newest_pkg(avail_pkgs, p->name) == NULL) {
            /* any packages that require this package we are about to remove should be scheduled to remove as well */
            slapt_vector_t *deps = slapt_is_required_by(global_config, avail_pkgs, installed_pkgs, to_install, to_remove, p);

            slapt_vector_t_foreach (const slapt_pkg_t *, dep, deps) {
                slapt_pkg_t *installed_dep = slapt_get_exact_pkg(installed_pkgs, dep->name, dep->version);

                /* if it is installed, we add it to the list */
                if (installed_dep != NULL) {
                    slapt_vector_t_add(obsolete, installed_dep);
                }
            }

            slapt_vector_t_free(deps);

            slapt_vector_t_add(obsolete, p);
        }
    }

    slapt_vector_t_free(to_install);
    slapt_vector_t_free(to_remove);
    return obsolete;
}

int slapt_pkg_t_qsort_cmp(const void *a, const void *b)
{
    int cmp = 0;

    slapt_pkg_t *pkg_a = *(slapt_pkg_t *const *)a;
    slapt_pkg_t *pkg_b = *(slapt_pkg_t *const *)b;

    if (!pkg_a->name || !pkg_b->name)
        return cmp;

    cmp = strcmp(pkg_a->name, pkg_b->name);

    if (cmp == 0) {
        if ((pkg_a->version && pkg_b->version) && (cmp = strverscmp(pkg_a->version, pkg_b->version)) == 0) {
            if (pkg_a->location && pkg_b->location) {
                return strcmp(pkg_a->location, pkg_b->location);
            } else {
                return cmp;
            }
        } else {
            return cmp;
        }
    } else {
        return cmp;
    }
}

char *slapt_pkg_t_filelist(const slapt_pkg_t *pkg)
{
    char *filelist = NULL;
    /* this only handles installed packages at the moment */
    if (!pkg->installed) {
        return filelist;
    }

    char *pkg_log_dirname = slapt_gen_package_log_dir_name();

    const size_t pkg_name_len = strlen(pkg->name) + strlen(pkg->version) + 2; /* for the - and \0 */
    char *pkg_name = slapt_calloc(pkg_name_len, sizeof *pkg_name);
    const int pkg_name_written = snprintf(pkg_name, pkg_name_len, "%s-%s", pkg->name, pkg->version);
    if (pkg_name_written <= 0 || (size_t)pkg_name_written != (pkg_name_len - 1)) {
        free(pkg_name);
        return NULL;
    }

    /* build the package filename including the package directory */
    const size_t pkg_f_name_len = strlen(pkg_log_dirname) + strlen(pkg_name) + 2;
    char *pkg_f_name = slapt_calloc(pkg_f_name_len, sizeof *pkg_f_name);
    const int pkg_f_name_written = snprintf(pkg_f_name, pkg_f_name_len, "%s/%s", pkg_log_dirname, pkg_name);
    if (pkg_f_name_written <= 0 || (size_t)pkg_f_name_written != (pkg_f_name_len - 1)) {
        fprintf(stderr, "slapt_pkg_t_filelist error for %s\n", pkg_name);
        exit(EXIT_FAILURE);
    }

    free(pkg_log_dirname);

    /* open the package log file so that we can mmap it and parse out the file list.  */
    FILE *pkg_f = slapt_open_file(pkg_f_name, "r");
    if (pkg_f == NULL)
        exit(EXIT_FAILURE);

    /* used with mmap */
    struct stat stat_buf;
    if (stat(pkg_f_name, &stat_buf) == -1) {
        if (errno)
            perror(pkg_f_name);

        fprintf(stderr, "stat failed: %s\n", pkg_f_name);
        exit(EXIT_FAILURE);
    }

    /* don't mmap empty files */
    if ((int)stat_buf.st_size < 1) {
        fclose(pkg_f);
        return NULL;
    }

    const size_t pls = (size_t)stat_buf.st_size;

    char *pkg_data = (char *)mmap(0, pls, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(pkg_f), 0);
    if (pkg_data == (void *)-1) {
        if (errno)
            perror(pkg_f_name);

        fprintf(stderr, "mmap failed: %s\n", pkg_f_name);
        exit(EXIT_FAILURE);
    }

    fclose(pkg_f);

    /* add \0 for strlen to work */
    pkg_data[pls - 1] = '\0';

    char *tmp_filelist = NULL;
    char *filelist_p = strstr(pkg_data, "FILE LIST");
    if (filelist_p != NULL) {
        char *nl = strchr(filelist_p, '\n');
        int finished_parsing = 0;

        if (nl != NULL)
            filelist_p = ++nl;

        size_t filelist_len = 0;
        while (!finished_parsing) {
            size_t tmp_len = 0;
            if ((nl = strchr(filelist_p, '\n')) != NULL) {
                tmp_len = (size_t)((nl - filelist_p) + 1);
            } else {
                tmp_len = strlen(filelist_p) + 1;
                finished_parsing = 1;
            }

            /* files in install/ are package metadata */
            if (strncmp(filelist_p, "./\n", 3) != 0 && strncmp(filelist_p, "install/", 8) != 0) {
                tmp_len += 1; /* prefix '/' */

                tmp_filelist = realloc(filelist, sizeof *filelist * (filelist_len + tmp_len + 1));

                if (tmp_filelist != NULL) {
                    filelist = tmp_filelist;
                    tmp_filelist = filelist + filelist_len;
                    tmp_filelist[0] = '/';
                    slapt_strlcpy(tmp_filelist + 1, filelist_p, tmp_len);
                    filelist_len += tmp_len;
                }
            }

            if (nl != NULL) {
                filelist_p = nl + 1;
            } else {
                filelist_p = NULL; /* last line consumed; loop exits */
            }
        }
    }

    /* munmap now that we are done */
    if (munmap(pkg_data, pls) == -1) {
        if (errno) {
            perror(pkg_f_name);
        }

        fprintf(stderr, "munmap failed: %s\n", pkg_f_name);
        exit(EXIT_FAILURE);
    }

    free(pkg_f_name);
    free(pkg_name);
    return filelist;
}

slapt_pkg_upgrade_t *slapt_pkg_upgrade_t_init(slapt_pkg_t *i, slapt_pkg_t *u)
{
    slapt_pkg_upgrade_t *upgrade = NULL;
    upgrade = slapt_malloc(sizeof *upgrade);
    upgrade->installed = i;
    upgrade->upgrade = u;
    return upgrade;
}

void slapt_pkg_upgrade_t_free(void *p)
{
    slapt_pkg_upgrade_t *upgrade = p;

    slapt_pkg_t_free(upgrade->installed);
    slapt_pkg_t_free(upgrade->upgrade);
    free(upgrade);
}

slapt_dependency_t *slapt_dependency_t_init(void)
{
    slapt_dependency_t *d = malloc(sizeof *d);
    d->alternatives = NULL;
    d->name = NULL;
    d->version = NULL;
    return d;
}

void slapt_dependency_t_free(void *p)
{
    slapt_dependency_t *d = p;

    if (d) {
        if (d->op != DEP_OP_OR) {
            if (d->name) free(d->name);
            if (d->version) free(d->version);
        } else {
            if (d->alternatives) slapt_vector_t_free(d->alternatives);
        }
        free(d);
    }
}

slapt_dependency_t *slapt_dependency_t_parse_required(const char *required)
{
    if (!required) {
        return NULL;
    }
    const size_t required_len = strlen(required);
    if (required_len == 0) {
        return NULL;
    }

    if (strchr(required, '|') != NULL) {
        slapt_dependency_t *d = slapt_dependency_t_init();
        d->op = DEP_OP_OR;
        d->alternatives = slapt_vector_t_init(slapt_dependency_t_free);
        slapt_vector_t *alts = slapt_parse_delimited_list(required, '|');
        slapt_vector_t_foreach (const char *, alt, alts) {
            slapt_dependency_t *alt_dep = slapt_dependency_t_parse_required(alt);
            slapt_vector_t_add(d->alternatives, alt_dep);
        }
        slapt_vector_t_free(alts);
        return d;
    }

    slapt_dependency_t *d = slapt_dependency_t_init();
    d->op = DEP_OP_ANY;

    const size_t skip_to_name = strspn(required, " ");
    const char *name = required + skip_to_name;
    const size_t pname_len = strcspn(name, " <=>");
    d->name = strndup(name, pname_len);

    if (required_len == pname_len) {
        return d;
    }

    if (strchr(required, '=')) {
        d->op = DEP_OP_EQ;
        if (strchr(required, '>')) {
            d->op = DEP_OP_GTE;
        } else if (strchr(required, '<')) {
            d->op = DEP_OP_LTE;
        }
    } else if (strchr(required, '>')) {
        d->op = DEP_OP_GT;
    } else if (strchr(required, '<')) {
        d->op = DEP_OP_LT;
    }

    const char *post_name = name + pname_len;
    const size_t skip_to_ver = strspn(post_name, "<=> ");
    if ((required_len - skip_to_name - pname_len - skip_to_ver) > 0) {
        const char *remaining = post_name + skip_to_ver;
        const size_t until_spaces = strcspn(remaining, " ");
        d->version = strndup(remaining, until_spaces);
    }

    return d;
}
