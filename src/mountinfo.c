// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file mountinfo.c
 * @brief Native parser for the Linux /proc/PID/mountinfo interface.
 *
 * Linux documents mountinfo as a stable procfs ABI. Parsing it internally
 * removes the libmount dependency while retaining device-number based mount
 * identity, escaped path handling and support for optional propagation fields.
 *
 * @author Shannon Smith
 * @copyright Copyright (c) 2000-2026 Shannon Smith
 * @license GPL-3.0-or-later
 */
#include "mountinfo.h"
#include "common.h"

#include <infiltratr/core.h>
#include <infiltratr/token.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *next_field(char **cursor)
{
    if (!cursor || !*cursor) return NULL;
    char *start = *cursor;
    while (*start && lsm_ascii_is_space((unsigned char)*start)) start++;
    if (!*start) {
        *cursor = start;
        return NULL;
    }

    char *end = start;
    while (*end && !lsm_ascii_is_space((unsigned char)*end)) end++;
    if (*end) *end++ = '\0';
    *cursor = end;
    return start;
}

static bool parse_device_number(const char *text,
                                unsigned *major_number,
                                unsigned *minor_number)
{
    if (!text || !major_number || !minor_number) return false;

    const char *cursor = text;
    uint64_t major_value = 0U;
    uint64_t minor_value = 0U;
    if (!infiltratr_parse_u64_token(&cursor, 10U, &major_value) ||
        *cursor != ':')
        return false;
    cursor++;
    if (!infiltratr_parse_u64_token(&cursor, 10U, &minor_value) ||
        *cursor != '\0' || major_value > UINT_MAX || minor_value > UINT_MAX)
        return false;

    *major_number = (unsigned)major_value;
    *minor_number = (unsigned)minor_value;
    return true;
}

static bool decode_mount_field(const char *encoded, char *decoded, size_t decoded_size)
{
    if (!encoded || !decoded || decoded_size == 0) return false;

    size_t output = 0;
    for (size_t input = 0; encoded[input]; input++) {
        unsigned char value = (unsigned char)encoded[input];
        if (value == '\\') {
            /* Kernel mountinfo quotes a backslash using three octal digits.
             * A malformed sequence or embedded NUL cannot be represented
             * faithfully as a mount identity in a C string. */
            if (!encoded[input + 1] || !encoded[input + 2] ||
                !encoded[input + 3] ||
                encoded[input + 1] < '0' || encoded[input + 1] > '7' ||
                encoded[input + 2] < '0' || encoded[input + 2] > '7' ||
                encoded[input + 3] < '0' || encoded[input + 3] > '7')
                return false;
            const unsigned octal =
                ((unsigned)(encoded[input + 1] - '0') << 6) |
                ((unsigned)(encoded[input + 2] - '0') << 3) |
                (unsigned)(encoded[input + 3] - '0');
            if (octal == 0U || octal > UCHAR_MAX) return false;
            value = (unsigned char)octal;
            input += 3;
        }
        if (output + 1 >= decoded_size) {
            decoded[0] = '\0';
            return false;
        }
        decoded[output++] = (char)value;
    }
    decoded[output] = '\0';
    return true;
}

static bool parse_mount_line(char *line, LsmMountInfoEntry *entry)
{
    if (!line || !entry) return false;

    char *cursor = line;
    const char *mount_id = next_field(&cursor);
    const char *parent_id = next_field(&cursor);
    const char *device_number = next_field(&cursor);
    const char *root = next_field(&cursor);
    const char *target = next_field(&cursor);
    const char *mount_options = next_field(&cursor);
    uint64_t validated_id = 0U;
    if (!mount_id || !parent_id || !device_number || !root || !target ||
        !mount_options ||
        !infiltratr_parse_u64(mount_id, 10U, &validated_id) ||
        !infiltratr_parse_u64(parent_id, 10U, &validated_id) ||
        root[0] != '/' || target[0] != '/')
        return false;

    const char *separator = NULL;
    for (char *field = next_field(&cursor); field; field = next_field(&cursor)) {
        if (strcmp(field, "-") == 0) {
            separator = field;
            break;
        }
    }
    if (!separator) return false;

    const char *filesystem = next_field(&cursor);
    const char *source = next_field(&cursor);
    const char *super_options = next_field(&cursor);
    if (!filesystem || !source || !super_options ||
        next_field(&cursor) != NULL) return false;

    LsmMountInfoEntry parsed = {0};
    if (!parse_device_number(device_number, &parsed.major_number,
                             &parsed.minor_number) ||
        !decode_mount_field(source, parsed.source, sizeof(parsed.source)) ||
        !decode_mount_field(target, parsed.target, sizeof(parsed.target)) ||
        !decode_mount_field(filesystem, parsed.filesystem,
                            sizeof(parsed.filesystem)))
        return false;

    *entry = parsed;
    return true;
}

bool lsm_mountinfo_visit_file_checked(const char *path,
                                      LsmMountInfoVisitor visitor,
                                      void *user_data,
                                      size_t *out_count)
{
    if (out_count) *out_count = 0U;
    if (!path || !visitor || !out_count) return false;

    FILE *stream = fopen(path, "re");
    if (!stream) stream = fopen(path, "r");
    if (!stream) return false;

    size_t count = 0U;
    bool stopped_early = false;
    char *line = NULL;
    size_t line_capacity = 0U;
    bool malformed = false;
    ssize_t length;
    while ((length = getline(&line, &line_capacity, stream)) >= 0) {
        /* /proc emits complete newline-terminated records. A malformed
         * record makes the inventory incomplete, not merely one row absent. */
        LsmMountInfoEntry entry = {0};
        if (length == 0 || line[length - 1] != '\n' ||
            memchr(line, '\0', (size_t)length) != NULL ||
            !parse_mount_line(line, &entry)) {
            malformed = true;
            errno = EINVAL;
            break;
        }
        count++;
        if (!visitor(&entry, user_data)) {
            stopped_early = true;
            break;
        }
    }

    const bool read_ok = !ferror(stream);
    free(line);
    const bool close_ok = fclose(stream) == 0;
    *out_count = count;
    return read_ok && close_ok && !stopped_early && !malformed;
}

