/* Putting a finished temporary file in place of a save, and finding the save again after a power cut.
 * The Vita's rename() removes the destination before it renames (VitaSDK newlib), so a plain rename over a
 * save has a moment with no save at all. The old file is moved aside instead: at every moment either
 * <dest> or <dest>.old holds a whole save. Copyright CBOC-Vita. MIT licence for this file. */
#pragma once
#include <errno.h>
#include <stdio.h>
#include <string>
#include <sys/stat.h>

/* a write cut between its two renames left only <dest>.old: it is the save */
static inline void recover_aside(const std::string &dest)
{
	std::string old = dest + ".old";
	struct stat st;
	if (stat(dest.c_str(), &st) != 0 && errno == ENOENT && stat(old.c_str(), &st) == 0) rename(old.c_str(), dest.c_str());
}

static inline bool promote(const char *tmp, const char *dest)
{
	std::string old = std::string(dest) + ".old";
	struct stat st;
	if (stat(dest, &st) != 0) {
		if (errno != ENOENT) return false;      /* the card did not answer: a rename now could remove a good save */
		return rename(tmp, dest) == 0;
	}
	remove(old.c_str());
	if (rename(dest, old.c_str()) != 0) return false;
	if (rename(tmp, dest) != 0) {
		int en = errno;
		rename(old.c_str(), dest);
		errno = en;
		return false;
	}
	remove(old.c_str());
	return true;
}
