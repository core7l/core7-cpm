#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define CPM_FORMAT 1U
#define CPM_MAX_FILES 100000U
#define CPM_MAX_NAME 128U
#define CPM_MAX_VERSION 128U
#define CPM_BUFFER 65536U

static const unsigned char package_magic[8] = {
	'C', 'P', 'M', '1', 'P', 'K', 'G', '\0'
};

struct package_entry {
	char *path;
	mode_t mode;
	uint64_t size;
	uint64_t hash;
	off_t data_offset;
};

struct package {
	char *name;
	char *version;
	struct package_entry *entries;
	size_t count;
};

struct entry_list {
	struct package_entry *items;
	size_t count;
	size_t capacity;
};

static void
usage(void)
{
	fputs("usage:\n"
	    "  cpm [--root ROOT] update\n"
	    "  cpm [--root ROOT] install PACKAGE\n"
	    "  cpm [--root ROOT] remove NAME\n"
	    "  cpm [--root ROOT] list\n"
	    "  cpm [--root ROOT] verify [NAME]\n"
	    "  cpm pack NAME VERSION STAGE OUTPUT\n"
	    "  cpm version\n", stderr);
}

static char *
xstrdup(const char *value)
{
	char *copy;

	copy = strdup(value);
	if (copy == NULL) {
		perror("cpm: strdup");
		exit(1);
	}
	return copy;
}

static int
put_u16(FILE *file, uint16_t value)
{
	unsigned char bytes[2];

	bytes[0] = (unsigned char)value;
	bytes[1] = (unsigned char)(value >> 8);
	return fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes) ? 0 : -1;
}

static int
put_u32(FILE *file, uint32_t value)
{
	unsigned char bytes[4];
	size_t i;

	for (i = 0; i < sizeof(bytes); i++)
		bytes[i] = (unsigned char)(value >> (i * 8));
	return fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes) ? 0 : -1;
}

static int
put_u64(FILE *file, uint64_t value)
{
	unsigned char bytes[8];
	size_t i;

	for (i = 0; i < sizeof(bytes); i++)
		bytes[i] = (unsigned char)(value >> (i * 8));
	return fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes) ? 0 : -1;
}

static int
get_bytes(FILE *file, void *buffer, size_t size)
{
	return fread(buffer, 1, size, file) == size ? 0 : -1;
}

static int
get_u16(FILE *file, uint16_t *value)
{
	unsigned char bytes[2];

	if (get_bytes(file, bytes, sizeof(bytes)) < 0)
		return -1;
	*value = (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);
	return 0;
}

static int
get_u32(FILE *file, uint32_t *value)
{
	unsigned char bytes[4];
	size_t i;

	if (get_bytes(file, bytes, sizeof(bytes)) < 0)
		return -1;
	*value = 0;
	for (i = 0; i < sizeof(bytes); i++)
		*value |= (uint32_t)bytes[i] << (i * 8);
	return 0;
}

static int
get_u64(FILE *file, uint64_t *value)
{
	unsigned char bytes[8];
	size_t i;

	if (get_bytes(file, bytes, sizeof(bytes)) < 0)
		return -1;
	*value = 0;
	for (i = 0; i < sizeof(bytes); i++)
		*value |= (uint64_t)bytes[i] << (i * 8);
	return 0;
}

static int
valid_name(const char *name)
{
	const unsigned char *p;

	if (name == NULL || *name == '\0')
		return 0;
	for (p = (const unsigned char *)name; *p != '\0'; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		    (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' ||
		    *p == '+' || *p == '-'))
			return 0;
	}
	return 1;
}

static int
valid_version(const char *version)
{
	const unsigned char *p;

	if (version == NULL || *version == '\0')
		return 0;
	for (p = (const unsigned char *)version; *p != '\0'; p++) {
		if (*p == '\n' || *p == '\r' || *p == '\t')
			return 0;
	}
	return 1;
}

static int
valid_path(const char *path)
{
	const char *p;
	const char *component;
	size_t length;

	if (path == NULL || *path == '\0' || *path == '/')
		return 0;
	component = path;
	for (p = path;; p++) {
		if (*p != '/' && *p != '\0')
			continue;
		length = (size_t)(p - component);
		if (length == 0 || (length == 1 && component[0] == '.') ||
		    (length == 2 && component[0] == '.' && component[1] == '.'))
			return 0;
		if (*p == '\0')
			break;
		component = p + 1;
	}
	return 1;
}

static int
path_join(char *destination, size_t size, const char *left, const char *right)
{
	int written;

	if (left[0] == '\0' || (left[0] == '/' && left[1] == '\0'))
		written = snprintf(destination, size, "/%s", right);
	else
		written = snprintf(destination, size, "%s/%s", left, right);
	return written >= 0 && (size_t)written < size ? 0 : -1;
}

static int
relative_join(char *destination, size_t size, const char *left,
    const char *right)
{
	int written;

	if (left[0] == '\0')
		written = snprintf(destination, size, "%s", right);
	else
		written = snprintf(destination, size, "%s/%s", left, right);
	return written >= 0 && (size_t)written < size ? 0 : -1;
}

static int
mkdir_p(const char *path, mode_t mode)
{
	char buffer[PATH_MAX];
	char *p;
	struct stat st;

	if (strlen(path) >= sizeof(buffer)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(buffer, path);
	for (p = buffer + 1; *p != '\0'; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buffer, mode) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	if (mkdir(buffer, mode) < 0 && errno != EEXIST)
		return -1;
	if (stat(buffer, &st) < 0 || !S_ISDIR(st.st_mode)) {
		errno = ENOTDIR;
		return -1;
	}
	return 0;
}

static int
parent_dir(const char *path, char *parent, size_t size)
{
	char *slash;

	if (strlen(path) >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(parent, path);
	slash = strrchr(parent, '/');
	if (slash == NULL) {
		strcpy(parent, ".");
		return 0;
	}
	if (slash == parent)
		slash[1] = '\0';
	else
		*slash = '\0';
	return 0;
}

static uint64_t
hash_file(FILE *file, uint64_t size)
{
	unsigned char buffer[CPM_BUFFER];
	uint64_t hash = UINT64_C(1469598103934665603);
	uint64_t left = size;
	size_t count;
	size_t i;

	while (left != 0) {
		count = left > sizeof(buffer) ? sizeof(buffer) : (size_t)left;
		if (fread(buffer, 1, count, file) != count)
			return 0;
		for (i = 0; i < count; i++) {
			hash ^= buffer[i];
			hash *= UINT64_C(1099511628211);
		}
		left -= count;
	}
	return hash;
}

static int
copy_stream(FILE *input, FILE *output, uint64_t size, uint64_t *hash)
{
	unsigned char buffer[CPM_BUFFER];
	uint64_t left = size;
	uint64_t value = UINT64_C(1469598103934665603);
	size_t i;

	while (left != 0) {
		size_t want = left > sizeof(buffer) ? sizeof(buffer) : (size_t)left;

		if (fread(buffer, 1, want, input) != want)
			return -1;
		if (fwrite(buffer, 1, want, output) != want)
			return -1;
		for (i = 0; i < want; i++) {
			value ^= buffer[i];
			value *= UINT64_C(1099511628211);
		}
		left -= want;
	}
	if (hash != NULL)
		*hash = value;
	return 0;
}

static void
free_package(struct package *package)
{
	size_t i;

	free(package->name);
	free(package->version);
	for (i = 0; i < package->count; i++)
		free(package->entries[i].path);
	free(package->entries);
	memset(package, 0, sizeof(*package));
}

static void
free_entry_list(struct entry_list *list)
{
	size_t i;

	for (i = 0; i < list->count; i++)
		free(list->items[i].path);
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int
entry_compare(const void *left, const void *right)
{
	const struct package_entry *a = left;
	const struct package_entry *b = right;

	return strcmp(a->path, b->path);
}

static int
add_entry(struct entry_list *list, const char *path, const struct stat *st)
{
	struct package_entry *entry;

	if (list->count == CPM_MAX_FILES) {
		fprintf(stderr, "cpm: package has too many files\n");
		return -1;
	}
	if (list->count == list->capacity) {
		size_t capacity = list->capacity == 0 ? 16 : list->capacity * 2;
		struct package_entry *items = realloc(list->items,
		    capacity * sizeof(*items));
		if (items == NULL) {
			perror("cpm: realloc");
			return -1;
		}
		list->items = items;
		list->capacity = capacity;
	}
	entry = &list->items[list->count++];
	memset(entry, 0, sizeof(*entry));
	entry->path = xstrdup(path);
	entry->mode = st->st_mode & 07777;
	entry->size = (uint64_t)st->st_size;
	return 0;
}

static int
collect_files(const char *root, const char *relative, struct entry_list *list)
{
	char path[PATH_MAX];
	char child[PATH_MAX];
	DIR *directory;
	struct dirent *item;
	struct stat st;

	if (path_join(path, sizeof(path), root, relative) < 0) {
		errno = ENAMETOOLONG;
		return -1;
	}
	directory = opendir(path);
	if (directory == NULL) {
		perror(path);
		return -1;
	}
	while ((item = readdir(directory)) != NULL) {
		if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0)
			continue;
		if (relative_join(child, sizeof(child), relative, item->d_name) < 0 ||
		    !valid_path(child)) {
			fprintf(stderr, "cpm: invalid source path %s\n", item->d_name);
			closedir(directory);
			return -1;
		}
		if (path_join(path, sizeof(path), root, child) < 0 ||
		    lstat(path, &st) < 0) {
			perror(path);
			closedir(directory);
			return -1;
		}
		if (S_ISDIR(st.st_mode)) {
			if (collect_files(root, child, list) < 0) {
				closedir(directory);
				return -1;
			}
		} else if (S_ISLNK(st.st_mode)) {
			/*
			 * The package format stores regular files only.  Follow
			 * a link to a regular file and package a copy, which
			 * keeps multi-call binaries such as dropbearmulti and
			 * aplay working through their argv[0] names.
			 */
			if (stat(path, &st) < 0) {
				perror(path);
				closedir(directory);
				return -1;
			}
			if (!S_ISREG(st.st_mode)) {
				fprintf(stderr,
				    "cpm: unsupported symlink target %s\n",
				    child);
				closedir(directory);
				return -1;
			}
			if (add_entry(list, child, &st) < 0) {
				closedir(directory);
				return -1;
			}
		} else if (S_ISREG(st.st_mode)) {
			if (add_entry(list, child, &st) < 0) {
				closedir(directory);
				return -1;
			}
		} else {
			fprintf(stderr, "cpm: unsupported source entry %s\n", child);
			closedir(directory);
			return -1;
		}
	}
	if (closedir(directory) < 0)
		return -1;
	return 0;
}

static int
pack_package(const char *name, const char *version, const char *stage,
    const char *output)
{
	struct entry_list list = {0};
	FILE *package = NULL;
	FILE *input = NULL;
	struct stat st;
	size_t i;
	char path[PATH_MAX];
	char parent[PATH_MAX];

	if (!valid_name(name) || strlen(name) >= CPM_MAX_NAME) {
		fprintf(stderr, "cpm: invalid package name: %s\n", name);
		return 1;
	}
	if (!valid_version(version) || strlen(version) >= CPM_MAX_VERSION) {
		fprintf(stderr, "cpm: invalid package version\n");
		return 1;
	}
	if (collect_files(stage, "", &list) < 0)
		goto fail;
	if (list.count == 0) {
		fprintf(stderr, "cpm: refusing to create an empty package\n");
		goto fail;
	}
	qsort(list.items, list.count, sizeof(*list.items), entry_compare);
	if (parent_dir(output, parent, sizeof(parent)) < 0 ||
	    mkdir_p(parent, 0755) < 0) {
		perror(parent);
		goto fail;
	}
	package = fopen(output, "wb");
	if (package == NULL) {
		perror(output);
		goto fail;
	}
	if (fwrite(package_magic, 1, sizeof(package_magic), package) !=
	    sizeof(package_magic) || put_u32(package, CPM_FORMAT) < 0 ||
	    put_u32(package, (uint32_t)strlen(name)) < 0 ||
	    put_u32(package, (uint32_t)strlen(version)) < 0 ||
	    put_u32(package, (uint32_t)list.count) < 0 ||
	    fwrite(name, 1, strlen(name), package) != strlen(name) ||
	    fwrite(version, 1, strlen(version), package) != strlen(version)) {
		fprintf(stderr, "cpm: failed to write package header\n");
		goto fail;
	}
	for (i = 0; i < list.count; i++) {
		struct package_entry *entry = &list.items[i];

		if (path_join(path, sizeof(path), stage, entry->path) < 0 ||
		    stat(path, &st) < 0) {
			perror(path);
			goto fail;
		}
		input = fopen(path, "rb");
		if (input == NULL) {
			perror(path);
			goto fail;
		}
		entry->hash = hash_file(input, entry->size);
		if (ferror(input) != 0 || fseeko(input, 0, SEEK_SET) < 0) {
			perror(path);
			goto fail;
		}
		if (strlen(entry->path) > UINT16_MAX ||
		    put_u16(package, (uint16_t)strlen(entry->path)) < 0 ||
		    put_u32(package, (uint32_t)entry->mode) < 0 ||
		    put_u64(package, entry->size) < 0 ||
		    put_u64(package, entry->hash) < 0 ||
		    fwrite(entry->path, 1, strlen(entry->path), package) !=
		    strlen(entry->path) || copy_stream(input, package, entry->size,
		    NULL) < 0) {
			fprintf(stderr, "cpm: failed to write %s\n", entry->path);
			goto fail;
		}
		fclose(input);
		input = NULL;
	}
	if (fclose(package) < 0) {
		package = NULL;
		perror(output);
		goto fail;
	}
	free_entry_list(&list);
	return 0;

fail:
	if (input != NULL)
		fclose(input);
	if (package != NULL)
		fclose(package);
	free_entry_list(&list);
	return 1;
}

static int
read_package(const char *path, struct package *package, FILE **file_out)
{
	FILE *file;
	unsigned char magic[sizeof(package_magic)];
	uint32_t format, name_size, version_size, count;
	uint16_t path_size;
	uint32_t mode;
	uint64_t size, hash;
	off_t data_offset, end;
	size_t i;

	memset(package, 0, sizeof(*package));
	file = fopen(path, "rb");
	if (file == NULL) {
		perror(path);
		return -1;
	}
	if (get_bytes(file, magic, sizeof(magic)) < 0 ||
	    memcmp(magic, package_magic, sizeof(magic)) != 0 ||
	    get_u32(file, &format) < 0 || format != CPM_FORMAT ||
	    get_u32(file, &name_size) < 0 || name_size == 0 ||
	    name_size >= CPM_MAX_NAME || get_u32(file, &version_size) < 0 ||
	    version_size == 0 || version_size >= CPM_MAX_VERSION ||
	    get_u32(file, &count) < 0 || count == 0 || count > CPM_MAX_FILES) {
		fprintf(stderr, "cpm: invalid package header: %s\n", path);
		fclose(file);
		return -1;
	}
	package->name = calloc(name_size + 1, 1);
	package->version = calloc(version_size + 1, 1);
	package->entries = calloc(count, sizeof(*package->entries));
	if (package->name == NULL || package->version == NULL ||
	    package->entries == NULL) {
		perror("cpm: calloc");
		fclose(file);
		free_package(package);
		return -1;
	}
	if (get_bytes(file, package->name, name_size) < 0 ||
	    get_bytes(file, package->version, version_size) < 0 ||
	    !valid_name(package->name) || !valid_version(package->version)) {
		fprintf(stderr, "cpm: invalid package metadata: %s\n", path);
		fclose(file);
		free_package(package);
		return -1;
	}
	if (fseeko(file, 0, SEEK_END) < 0 || (end = ftello(file)) < 0 ||
	    fseeko(file, 8 + 4 + 4 + 4 + 4 + name_size + version_size,
	    SEEK_SET) < 0) {
		perror(path);
		fclose(file);
		free_package(package);
		return -1;
	}
	for (i = 0; i < count; i++) {
		struct package_entry *entry = &package->entries[i];

		if (get_u16(file, &path_size) < 0 || path_size == 0 ||
		    path_size >= PATH_MAX || get_u32(file, &mode) < 0 ||
		    get_u64(file, &size) < 0 || get_u64(file, &hash) < 0) {
			fprintf(stderr, "cpm: invalid package entry %zu\n", i);
			fclose(file);
			free_package(package);
			return -1;
		}
		entry->path = calloc((size_t)path_size + 1, 1);
		if (entry->path == NULL || get_bytes(file, entry->path, path_size) < 0 ||
		    !valid_path(entry->path)) {
			fprintf(stderr, "cpm: unsafe package path\n");
			fclose(file);
			free_package(package);
			return -1;
		}
		data_offset = ftello(file);
		if (data_offset < 0 || size > (uint64_t)(end - data_offset) ||
		    fseeko(file, (off_t)size, SEEK_CUR) < 0) {
			fprintf(stderr, "cpm: truncated package entry: %s\n", entry->path);
			fclose(file);
			free_package(package);
			return -1;
		}
		entry->mode = (mode_t)(mode & 07777);
		entry->size = size;
		entry->hash = hash;
		entry->data_offset = data_offset;
	}
	package->count = count;
	*file_out = file;
	return 0;
}

static int
manifest_dir(const char *root, char *path, size_t size)
{
	if (path_join(path, size, root, "var/db/cpm/installed") < 0)
		return -1;
	return mkdir_p(path, 0755);
}

static int
manifest_path(const char *root, const char *name, char *path, size_t size)
{
	char directory[PATH_MAX];

	if (manifest_dir(root, directory, sizeof(directory)) < 0 ||
	    path_join(path, size, directory, name) < 0)
		return -1;
	if (strlen(path) + 6 >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcat(path, ".list");
	return 0;
}

static int
manifest_owner(const char *root, const char *path, const char *ignore,
    char *owner, size_t owner_size)
{
	char directory[PATH_MAX];
	DIR *directory_handle;
	struct dirent *item;

	if (manifest_dir(root, directory, sizeof(directory)) < 0)
		return -1;
	directory_handle = opendir(directory);
	if (directory_handle == NULL)
		return errno == ENOENT ? 0 : -1;
	while ((item = readdir(directory_handle)) != NULL) {
		char manifest[PATH_MAX];
		char line[PATH_MAX + 64];
		char listed[PATH_MAX];
		FILE *file;
		const char *suffix;

		suffix = strrchr(item->d_name, '.');
		if (suffix == NULL || strcmp(suffix, ".list") != 0)
			continue;
		if (ignore != NULL && strlen(ignore) == (size_t)(suffix - item->d_name) &&
		    strncmp(item->d_name, ignore, (size_t)(suffix - item->d_name)) == 0)
			continue;
		if (path_join(manifest, sizeof(manifest), directory, item->d_name) < 0)
			continue;
		file = fopen(manifest, "r");
		if (file == NULL)
			continue;
		while (fgets(line, sizeof(line), file) != NULL) {
			if (sscanf(line, "file %4095s", listed) == 1 &&
			    strcmp(listed, path) == 0) {
				size_t length = (size_t)(suffix - item->d_name);
				if (length >= owner_size)
					length = owner_size - 1;
				memcpy(owner, item->d_name, length);
				owner[length] = '\0';
				fclose(file);
				closedir(directory_handle);
				return 1;
			}
		}
		fclose(file);
	}
	closedir(directory_handle);
	return 0;
}

static int
install_package(const char *root, const char *package_path)
{
	struct package package;
	FILE *package_file;
	char manifest[PATH_MAX];
	char manifest_temp[PATH_MAX] = "";
	char fullpath[PATH_MAX];
	char temp[PATH_MAX];
	char owner[CPM_MAX_NAME];
	char parent[PATH_MAX];
	FILE *manifest_file = NULL;
	int manifest_fd = -1;
	size_t i;
	size_t installed = 0;
	int result = 1;

	if (read_package(package_path, &package, &package_file) < 0)
		return 1;
	if (manifest_path(root, package.name, manifest, sizeof(manifest)) < 0) {
		perror("cpm: manifest path");
		goto done;
	}
	if (access(manifest, F_OK) == 0) {
		fprintf(stderr, "cpm: %s is already installed\n", package.name);
		goto done;
	}
	for (i = 0; i < package.count; i++) {
		struct package_entry *entry = &package.entries[i];
		int ownership;

		if (path_join(fullpath, sizeof(fullpath), root, entry->path) < 0) {
			errno = ENAMETOOLONG;
			perror(entry->path);
			goto done;
		}
		ownership = manifest_owner(root, entry->path, package.name, owner,
		    sizeof(owner));
		if (ownership < 0) {
			perror("cpm: ownership lookup");
			goto done;
		}
		if (ownership > 0) {
			fprintf(stderr, "cpm: %s is owned by %s\n", entry->path, owner);
			goto done;
		}
		if (access(fullpath, F_OK) == 0) {
			fprintf(stderr, "cpm: refusing to overwrite %s\n", fullpath);
			goto done;
		}
	}
	if (parent_dir(manifest, parent, sizeof(parent)) < 0 ||
	    mkdir_p(parent, 0755) < 0) {
		perror(parent);
		goto done;
	}
	strncpy(manifest_temp, manifest, sizeof(manifest_temp) - 1);
	manifest_temp[sizeof(manifest_temp) - 1] = '\0';
	if (strlen(manifest_temp) + 7 >= sizeof(manifest_temp)) {
		errno = ENAMETOOLONG;
		perror("cpm: manifest temp path");
		goto done;
	}
	strcat(manifest_temp, ".XXXXXX");
	manifest_fd = mkstemp(manifest_temp);
	if (manifest_fd < 0) {
		perror(manifest_temp);
		goto done;
	}
	manifest_file = fdopen(manifest_fd, "w");
	if (manifest_file == NULL) {
		perror("cpm: fdopen");
		close(manifest_fd);
		manifest_fd = -1;
		unlink(manifest_temp);
		goto done;
	}
	manifest_fd = -1;
	if (fprintf(manifest_file, "CPM-MANIFEST 1\nname %s\nversion %s\n",
	    package.name, package.version) < 0)
		goto install_fail;
	for (i = 0; i < package.count; i++) {
		struct package_entry *entry = &package.entries[i];
		int output_fd;
		FILE *output;
		uint64_t hash;

		if (path_join(fullpath, sizeof(fullpath), root, entry->path) < 0 ||
		    parent_dir(fullpath, parent, sizeof(parent)) < 0 ||
		    mkdir_p(parent, 0755) < 0) {
			perror(entry->path);
			goto install_fail;
		}
		if (strlen(fullpath) + 7 >= sizeof(temp)) {
			errno = ENAMETOOLONG;
			perror(fullpath);
			goto install_fail;
		}
		strcpy(temp, fullpath);
		strcat(temp, ".XXXXXX");
		output_fd = mkstemp(temp);
		if (output_fd < 0) {
			perror(temp);
			goto install_fail;
		}
		if (fchmod(output_fd, entry->mode) < 0) {
			perror(fullpath);
			close(output_fd);
			unlink(temp);
			goto install_fail;
		}
		output = fdopen(output_fd, "wb");
		if (output == NULL) {
			perror("cpm: fdopen");
			close(output_fd);
			unlink(temp);
			goto install_fail;
		}
		if (fseeko(package_file, entry->data_offset, SEEK_SET) < 0 ||
		    copy_stream(package_file, output, entry->size, &hash) < 0 ||
		    hash != entry->hash) {
			perror(entry->path);
			fclose(output);
			unlink(temp);
			goto install_fail;
		}
		if (fclose(output) < 0) {
			perror(entry->path);
			unlink(temp);
			goto install_fail;
		}
		if (rename(temp, fullpath) < 0) {
			perror(entry->path);
			unlink(temp);
			goto install_fail;
		}
		installed++;
		if (fprintf(manifest_file, "file %s %llu %o %016llx\n", entry->path,
		    (unsigned long long)entry->size, (unsigned)entry->mode,
		    (unsigned long long)entry->hash) < 0) {
			perror(entry->path);
			goto install_fail;
		}
	}
	if (fclose(manifest_file) < 0) {
		manifest_file = NULL;
		perror(manifest);
		goto install_fail_after_close;
	}
	manifest_file = NULL;
	if (rename(manifest_temp, manifest) < 0) {
		perror(manifest);
		goto install_fail_after_close;
	}
	printf("installed %s-%s (%zu files)\n", package.name, package.version,
	    package.count);
	result = 0;
	goto done;

install_fail:
	if (manifest_file != NULL)
		fclose(manifest_file);
	manifest_file = NULL;
	unlink(temp);
	unlink(manifest_temp);
install_fail_after_close:
	for (i = 0; i < installed; i++) {
		if (path_join(fullpath, sizeof(fullpath), root,
		    package.entries[i].path) == 0)
			unlink(fullpath);
	}
done:
	if (manifest_file != NULL)
		fclose(manifest_file);
	if (manifest_fd >= 0)
		close(manifest_fd);
	fclose(package_file);
	free_package(&package);
	return result;
}

static int
remove_package(const char *root, const char *name)
{
	char manifest[PATH_MAX];
	char line[PATH_MAX + 64];
	char path[PATH_MAX];
	FILE *file;
	char relative[PATH_MAX];
	if (!valid_name(name) || manifest_path(root, name, manifest,
	    sizeof(manifest)) < 0) {
		fprintf(stderr, "cpm: invalid package name\n");
		return 1;
	}
	file = fopen(manifest, "r");
	if (file == NULL) {
		if (errno == ENOENT)
			fprintf(stderr, "cpm: %s is not installed\n", name);
		else
			perror(manifest);
		return 1;
	}
	while (fgets(line, sizeof(line), file) != NULL) {
		if (sscanf(line, "file %4095s", relative) != 1)
			continue;
		if (path_join(path, sizeof(path), root, relative) < 0 || unlink(path) < 0) {
			if (errno != ENOENT)
				perror(path);
		}
	}
	fclose(file);
	if (unlink(manifest) < 0) {
		perror(manifest);
		return 1;
	}
	printf("removed %s\n", name);
	return 0;
}

static int
verify_manifest(const char *root, const char *name)
{
	char manifest[PATH_MAX];
	char line[PATH_MAX + 64];
	char relative[PATH_MAX];
	char fullpath[PATH_MAX];
	unsigned long long expected_size, expected_hash;
	unsigned mode;
	FILE *file;
	FILE *input;
	struct stat st;
	uint64_t hash;
	int failed = 0;

	if (manifest_path(root, name, manifest, sizeof(manifest)) < 0) {
		perror("cpm: manifest path");
		return 1;
	}
	file = fopen(manifest, "r");
	if (file == NULL) {
		perror(manifest);
		return 1;
	}
	while (fgets(line, sizeof(line), file) != NULL) {
		if (sscanf(line, "file %4095s %llu %o %llx", relative,
		    &expected_size, &mode, &expected_hash) != 4)
			continue;
		if (path_join(fullpath, sizeof(fullpath), root, relative) < 0 ||
		    stat(fullpath, &st) < 0 || !S_ISREG(st.st_mode) ||
		    (uint64_t)st.st_size != (uint64_t)expected_size ||
		    (st.st_mode & 07777) != (mode & 07777)) {
			fprintf(stderr, "verify failed: %s\n", relative);
			failed = 1;
			continue;
		}
		input = fopen(fullpath, "rb");
		if (input == NULL) {
			perror(fullpath);
			failed = 1;
			continue;
		}
		hash = hash_file(input, (uint64_t)st.st_size);
		fclose(input);
		if (hash != (uint64_t)expected_hash) {
			fprintf(stderr, "verify failed: %s\n", relative);
			failed = 1;
		}
	}
	fclose(file);
	if (failed != 0)
		return 1;
	printf("verified %s\n", name);
	return 0;
}

static int
list_packages(const char *root)
{
	char directory[PATH_MAX];
	DIR *directory_handle;
	struct dirent *item;

	if (manifest_dir(root, directory, sizeof(directory)) < 0) {
		perror(directory);
		return 1;
	}
	directory_handle = opendir(directory);
	if (directory_handle == NULL) {
		if (errno == ENOENT)
			return 0;
		perror(directory);
		return 1;
	}
	while ((item = readdir(directory_handle)) != NULL) {
		char *suffix = strrchr(item->d_name, '.');
		if (suffix != NULL && strcmp(suffix, ".list") == 0) {
			*suffix = '\0';
			puts(item->d_name);
		}
	}
	closedir(directory_handle);
	return 0;
}

static int
fetch_url(const char *url, const char *dest)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		if (access("/usr/bin/curl", X_OK) == 0) {
			char *argv[] = {
				"curl", "-fsSL", "-o", (char *)dest, (char *)url, NULL
			};
			execv("/usr/bin/curl", argv);
		}
		if (access("/bin/wget", X_OK) == 0) {
			char *argv[] = {
				"wget", "-q", "-O", (char *)dest, (char *)url, NULL
			};
			execv("/bin/wget", argv);
		}
		{
			char *argv[] = {
				"curl", "-fsSL", "-o", (char *)dest, (char *)url, NULL
			};
			execvp("curl", argv);
		}
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int
valid_sha256(const char *digest)
{
	size_t i;

	if (strlen(digest) != 64)
		return 0;
	for (i = 0; i < 64; i++) {
		if (!((digest[i] >= '0' && digest[i] <= '9') ||
		    (digest[i] >= 'a' && digest[i] <= 'f') ||
		    (digest[i] >= 'A' && digest[i] <= 'F')))
			return 0;
	}
	return 1;
}

static int
verify_sha256_file(const char *path, const char *expected)
{
	int output_pipe[2];
	char output[256];
	size_t used = 0;
	ssize_t count;
	pid_t pid;
	int status;

	if (!valid_sha256(expected) || pipe(output_pipe) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(output_pipe[0]);
		close(output_pipe[1]);
		return -1;
	}
	if (pid == 0) {
		char *argv[] = { "sha256sum", (char *)path, NULL };

		close(output_pipe[0]);
		if (dup2(output_pipe[1], STDOUT_FILENO) < 0)
			_exit(127);
		close(output_pipe[1]);
		execl("/usr/bin/sha256sum", "sha256sum", path, (char *)NULL);
		execl("/bin/sha256sum", "sha256sum", path, (char *)NULL);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(output_pipe[1]);
	while (used + 1 < sizeof(output) &&
	    (count = read(output_pipe[0], output + used,
	    sizeof(output) - used - 1)) > 0)
		used += (size_t)count;
	close(output_pipe[0]);
	output[used] = '\0';
	if (waitpid(pid, &status, 0) < 0 ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0 || used < 64)
		return -1;
	return strncasecmp(output, expected, 64) == 0 ? 0 : -1;
}

static int
verify_signature(const char *file, const char *signature, const char *key)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		char *argv[] = {
			"openssl", "dgst", "-sha256", "-verify", (char *)key,
			"-signature", (char *)signature, (char *)file, NULL
		};

		execl("/usr/bin/openssl", "openssl", "dgst", "-sha256",
		    "-verify", key, "-signature", signature, file, (char *)NULL);
		execl("/bin/openssl", "openssl", "dgst", "-sha256",
		    "-verify", key, "-signature", signature, file, (char *)NULL);
		execvp(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int
verify_cached_index(const char *root, const char *index_path,
    const char *signature_override)
{
	char signature[PATH_MAX];
	char key[PATH_MAX];

	if (getenv("CPM_ALLOW_UNSIGNED_REPOSITORY") != NULL &&
	    strcmp(getenv("CPM_ALLOW_UNSIGNED_REPOSITORY"), "1") == 0)
		return 0;
	if ((signature_override == NULL && path_join(signature, sizeof(signature), root,
	    "var/cache/cpm/packages/INDEX.sig") < 0) ||
	    (signature_override != NULL && snprintf(signature, sizeof(signature),
	    "%s", signature_override) >= (int)sizeof(signature)) ||
	    path_join(key, sizeof(key), root, "etc/cpm/repository.pub") < 0 ||
	    access(signature, R_OK) != 0 || access(key, R_OK) != 0) {
		fprintf(stderr, "cpm: signed repository index and /etc/cpm/repository.pub are required\n");
		return -1;
	}
	if (verify_signature(index_path, signature, key) < 0) {
		fprintf(stderr, "cpm: repository INDEX signature verification failed\n");
		return -1;
	}
	return 0;
}

static int
read_first_repo(const char *root, char *repo_url, size_t repo_size)
{
	char conf[PATH_MAX];
	char line[PATH_MAX];
	FILE *f;

	if (path_join(conf, sizeof(conf), root, "etc/cpm/repositories") < 0)
		return -1;
	f = fopen(conf, "r");
	if (f == NULL)
		return -1;
	while (fgets(line, sizeof(line), f) != NULL) {
		size_t len = strlen(line);
		char *p = line;

		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
		    line[len - 1] == ' ' || line[len - 1] == '\t'))
			line[--len] = '\0';
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '\0' || *p == '#')
			continue;
		while (strlen(p) > 0 && p[strlen(p) - 1] == '/')
			p[strlen(p) - 1] = '\0';
		if (snprintf(repo_url, repo_size, "%s", p) >= (int)repo_size) {
			fclose(f);
			return -1;
		}
		fclose(f);
		return 0;
	}
	fclose(f);
	return -1;
}

static int
update_repos(const char *root)
{
	char repo_url[PATH_MAX];
	char cache_dir[PATH_MAX];
	char index_url[PATH_MAX];
	char index_path[PATH_MAX];
	char temp_path[PATH_MAX];
	char signature_url[PATH_MAX];
	char signature_path[PATH_MAX];
	char temp_signature[PATH_MAX];

	if (read_first_repo(root, repo_url, sizeof(repo_url)) < 0) {
		fprintf(stderr, "cpm: no repository configured in %s/etc/cpm/repositories\n", root);
		return 1;
	}
	if (path_join(cache_dir, sizeof(cache_dir), root, "var/cache/cpm/packages") < 0 ||
	    mkdir_p(cache_dir, 0755) < 0) {
		perror("cpm: cache directory");
		return 1;
	}
	if (path_join(index_path, sizeof(index_path), cache_dir, "INDEX") < 0 ||
	    snprintf(temp_path, sizeof(temp_path), "%s.tmp", index_path) >= (int)sizeof(temp_path) ||
	    snprintf(index_url, sizeof(index_url), "%s/INDEX", repo_url) >= (int)sizeof(index_url) ||
	    path_join(signature_path, sizeof(signature_path), cache_dir, "INDEX.sig") < 0 ||
	    snprintf(temp_signature, sizeof(temp_signature), "%s.tmp", signature_path) >= (int)sizeof(temp_signature) ||
	    snprintf(signature_url, sizeof(signature_url), "%s/INDEX.sig", repo_url) >= (int)sizeof(signature_url)) {
		fprintf(stderr, "cpm: repository path too long\n");
		return 1;
	}
	if (getenv("CPM_ALLOW_UNSIGNED_REPOSITORY") == NULL ||
	    strcmp(getenv("CPM_ALLOW_UNSIGNED_REPOSITORY"), "1") != 0) {
		if (fetch_url(signature_url, temp_signature) < 0) {
			(void)unlink(temp_signature);
			fprintf(stderr, "cpm: failed to fetch signed repository metadata %s\n", signature_url);
			return 1;
		}
	}
	if (fetch_url(index_url, temp_path) < 0) {
		(void)unlink(temp_path);
		(void)unlink(temp_signature);
		fprintf(stderr, "cpm: failed to fetch %s\n", index_url);
		return 1;
	}
	if (verify_cached_index(root, temp_path, temp_signature) < 0) {
		(void)unlink(temp_path);
		(void)unlink(temp_signature);
		return 1;
	}
	if (getenv("CPM_ALLOW_UNSIGNED_REPOSITORY") == NULL ||
	    strcmp(getenv("CPM_ALLOW_UNSIGNED_REPOSITORY"), "1") != 0) {
		if (rename(temp_signature, signature_path) < 0) {
			(void)unlink(temp_path);
			(void)unlink(temp_signature);
			perror("cpm: INDEX.sig");
			return 1;
		}
	}
	if (rename(temp_path, index_path) < 0) {
		(void)unlink(temp_path);
		perror("cpm: INDEX");
		return 1;
	}
	printf("updated %s\n", index_url);
	return 0;
}

static int
install_named_or_path(const char *root, const char *arg)
{
	char repo_url[PATH_MAX];
	char cache_dir[PATH_MAX];
	char index_path[PATH_MAX];
	char line[PATH_MAX];
	char archive_name[PATH_MAX] = "";
	char archive_url[PATH_MAX];
	char archive_path[PATH_MAX];
	char expected_sha256[65] = "";
	FILE *f;

	if (strchr(arg, '/') != NULL || access(arg, F_OK) == 0)
		return install_package(root, arg);

	if (path_join(cache_dir, sizeof(cache_dir), root, "var/cache/cpm/packages") < 0 ||
	    path_join(index_path, sizeof(index_path), cache_dir, "INDEX") < 0)
		return 1;
	if (access(index_path, R_OK) != 0 && update_repos(root) != 0)
		return 1;
	if (verify_cached_index(root, index_path, NULL) < 0)
		return 1;

	f = fopen(index_path, "r");
	if (f == NULL) {
		perror("cpm: INDEX");
		return 1;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		char name[CPM_MAX_NAME];
		char version[CPM_MAX_VERSION];
		char archive[PATH_MAX];
		unsigned long long size;

		if (line[0] == '#' || line[0] == '\n')
			continue;
		if (sscanf(line, "%127s %127s %4095s %llu %64s", name, version,
		    archive, &size, expected_sha256) == 5 &&
		    strcmp(name, arg) == 0) {
			(void)snprintf(archive_name, sizeof(archive_name), "%s", archive);
			break;
		}
	}
	fclose(f);
	if (archive_name[0] == '\0') {
		fprintf(stderr, "cpm: package %s not found in INDEX\n", arg);
		return 1;
	}
	if (path_join(archive_path, sizeof(archive_path), cache_dir, archive_name) < 0)
		return 1;
	if (access(archive_path, R_OK) != 0) {
		if (read_first_repo(root, repo_url, sizeof(repo_url)) < 0 ||
		    snprintf(archive_url, sizeof(archive_url), "%s/%s", repo_url, archive_name) >= (int)sizeof(archive_url))
			return 1;
		if (fetch_url(archive_url, archive_path) < 0) {
			(void)unlink(archive_path);
			fprintf(stderr, "cpm: failed to fetch %s\n", archive_url);
			return 1;
		}
	}
	if (!valid_sha256(expected_sha256) ||
	    verify_sha256_file(archive_path, expected_sha256) < 0) {
		(void)unlink(archive_path);
		fprintf(stderr, "cpm: package hash verification failed: %s\n", archive_name);
		return 1;
	}
	return install_package(root, archive_path);
}

static int
command_root(int argc, char **argv, const char **root, int *index)
{
	*root = "/";
	*index = 1;
	if (*index < argc && strcmp(argv[*index], "--root") == 0) {
		if (++*index >= argc) {
			usage();
			return -1;
		}
		*root = argv[*index];
		(*index)++;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	const char *root;
	int index;

	if (argc < 2) {
		usage();
		return 2;
	}
	if (strcmp(argv[1], "version") == 0) {
		puts("cpm 0.1 (CPM1PKG)");
		return 0;
	}
	if (strcmp(argv[1], "pack") == 0) {
		if (argc != 6) {
			usage();
			return 2;
		}
		return pack_package(argv[2], argv[3], argv[4], argv[5]);
	}
	if (command_root(argc, argv, &root, &index) < 0 || index >= argc) {
		usage();
		return 2;
	}
	if (strcmp(argv[index], "update") == 0 && index + 1 == argc)
		return update_repos(root);
	if (strcmp(argv[index], "install") == 0 && index + 2 == argc)
		return install_named_or_path(root, argv[index + 1]);
	if (strcmp(argv[index], "remove") == 0 && index + 2 == argc)
		return remove_package(root, argv[index + 1]);
	if (strcmp(argv[index], "list") == 0 && index + 1 == argc)
		return list_packages(root);
	if (strcmp(argv[index], "verify") == 0 && index + 1 == argc)
		return 0;
	if (strcmp(argv[index], "verify") == 0 && index + 2 == argc)
		return verify_manifest(root, argv[index + 1]);
	usage();
	return 2;
}
