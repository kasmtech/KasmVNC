#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/rand.h>
#include <crypt.h>
#include <fcntl.h>
#include <libgen.h>

#include "kasmpasswd.h"

#define SALT_LEN 21

void kasmpasswd_hash(const char *pass, char *hash) {
	static const char valid[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	unsigned char raw[SALT_LEN - 5];
	char salt[SALT_LEN];

	hash[0] = '\0';

	if (!RAND_bytes(raw, sizeof(raw))) {
		fprintf(stderr, "Error: OpenSSL failed to generate a secure random salt.\n");
		exit(1);
	}

	salt[0] = '$';
	salt[1] = '5';
	salt[2] = '$';

	for (size_t i = 0; i < sizeof(raw); i++)
		salt[i + 3] = valid[raw[i] & 0x3f];

	salt[SALT_LEN - 2] = '$';
	salt[SALT_LEN - 1] = '\0';

	struct crypt_data cdata;
	cdata.initialized = 0;

	const char *encrypted = crypt_r(pass, salt, &cdata);
	if (!encrypted)
		return;

	strncpy(hash, encrypted, PASSWORD_LEN - 1);
	hash[PASSWORD_LEN - 1] = '\0';
}

int kasmpasswd_verify(const char *pass, const char *hash) {
	if (!pass || !hash)
		return 0;

	struct crypt_data cdata;
	cdata.initialized = 0;

	const char *result = crypt_r(pass, hash, &cdata);
	return result && !strcmp(result, hash);
}

struct kasmpasswd_t *readkasmpasswd(const char path[]) {

	struct kasmpasswd_t *set = calloc(sizeof(struct kasmpasswd_t), 1);
	FILE *f = fopen(path, "r");
	if (!f)
		return set;

	// Count lines
	unsigned lines = 0;
	char buf[4096];

	while (fgets(buf, 4096, f)) {
		lines++;
	}

	rewind(f);

	set->entries = calloc(sizeof(struct kasmpasswd_entry_t), lines);

	unsigned cur = 0;
	while (fgets(buf, 4096, f)) {
		char *lim = strchr(buf, ':');
		if (!lim)
			continue;
		*lim = '\0';
		lim++;

		const char * const pw = lim;

		lim = strchr(lim, ':');
		if (!lim)
			continue;
		*lim = '\0';
		lim++;

		const char * const perms = lim;

		lim = strchr(lim, '\n');
		if (lim)
			*lim = '\0';

		if (strlen(buf) + 1 > sizeof(((struct kasmpasswd_entry_t *)0)->user)) {
			fprintf(stderr, "Username %s too long\n", buf);
			continue;
		}
		if (strlen(pw) + 1 > sizeof(((struct kasmpasswd_entry_t *)0)->password)) {
			fprintf(stderr, "Password for user %s too long\n", buf);
			continue;
		}

		strcpy(set->entries[cur].user, buf);
		strcpy(set->entries[cur].password, pw);

		if (strchr(perms, 'r'))
			set->entries[cur].read = 1;
		if (strchr(perms, 'w'))
			set->entries[cur].write = 1;
		if (strchr(perms, 'o'))
			set->entries[cur].owner = 1;

		cur++;
	}

	fclose(f);

	set->num = cur;

	return set;
}

int write_kasm_passwd(const char path[], const struct kasmpasswd_t *set) {
    int result = -1;

	if (!set || !set->entries || !set->num)
		return result;

    char tmp_name[PATH_MAX];
    snprintf(tmp_name, PATH_MAX, "%s", path);
    const char *dir_name = dirname(tmp_name);

    char dest[PATH_MAX];
    snprintf(dest, PATH_MAX, "%s/kasmvnc_secret_XXXXXX", dir_name);
    tmp_name[PATH_MAX - 1] = '\0';

	const int fd = mkstemp(dest);
	if (fd == -1) {
		perror("mkstemp");
		return result;
	}

	FILE *f = fdopen(fd, "w");
#ifdef _WIN32
	if (f)
		_setmode(fd, _O_BINARY); // keep LF line endings, as on Linux
#endif
	if (!f) {
		perror("fdopen");
	    close(fd);
	    unlink(dest);

	    return result;
	}

	for (unsigned i = 0; i < set->num; i++) {
		if (!set->entries[i].user[0])
			continue;

		fprintf(f, "%s:%s:%s%s%s\n",
			set->entries[i].user,
			set->entries[i].password,
			set->entries[i].read ? "r" : "",
			set->entries[i].write ? "w" : "",
			set->entries[i].owner ? "o" : "");
	}

    fflush(f);
    fsync(fd);

#ifdef _WIN32
	// Windows cannot rename an open file, and rename() does not replace an
	// existing destination; close first and replace atomically.
	fclose(f);
	f = NULL;
	if (!MoveFileExA(dest, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
#else
	if (rename(dest, path)) {
#endif
		fprintf(stderr, "Failed writing the password file %s\n", path);
	    unlink(dest);

		goto cleanup;
	}

	chmod(path, S_IRUSR|S_IWUSR);
	result = 0;

cleanup:
    if (f)
        fclose(f);

	return result;
}
