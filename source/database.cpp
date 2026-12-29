/*
 * This file is part of VitaDB Downloader
 * Copyright 2025 Rinnegatamante
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation, version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */
 
#include <iostream>
#include <string>
#include <locale>
#include <codecvt>
#include <ctype.h>
#include <stdio.h>
#include <malloc.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <cmath>
#include <vitasdk.h>
#include <vitaGL.h>
#include "catalog.h"
#include "database.h"
#include "robin_hood.h"
#include "dialogs.h"
#include "extractor.h"
#include "network.h"
#include "utils.h"

ThemeSelection *themes = nullptr;
AppSelection *apps = nullptr;
AppSelection *psp_apps = nullptr;
TrophySelection *trophies = nullptr;
std::vector<std::string> daemon_blacklist;
std::vector<std::string> favorites;
bool favorites_old_format = false;

// Favorites are stored as V0001/P0001 since Vita and PSP entries have
// overlapping ids.
static std::string favorite_record(bool is_psp, const char *id) {
	char record[16];
	snprintf(record, sizeof(record), "%c%04d", is_psp ? 'P' : 'V', atoi(id));
	return record;
}

char *hardcoded_daemon_blacklist[] = {
	"ABCD12345",
	"DEDALOX64",
	"RETROVITA",
	"JULIUS001",
	"DVLX00001",
	"GMSV00001",
	"MAIM00001",
	"MLCL00003",
	"OPENTITUS",
	"REGEDIT01",
	"SVMP00001",
	"SWKK00001",
	"VID000016",
	"VITAPONG0",
	"VSCU00001",
	"XASH00001"
};

extern char boot_params[1024];
extern AppSelection *to_download;

const char *sort_modes_apps_str[13] = {
	"Recently Added",
	"Recently Updated",
	"Oldest",
	"Most Downloaded",
	"Least Downloaded",
	"Alphabetical (A-Z)",
	"Alphabetical (Z-A)",
	"Smallest",
	"Largest",
	"Highest Game Score",
	"Lowest Game Score",
	"Highest Reviewers Score",
	"Lowest Reviewers Score"
};

const char *sort_modes_themes_str[2] = {
	"Alphabetical (A-Z)",
	"Alphabetical (Z-A)"
};

static const char *aux_main_files[6] = {
	"Media/sharedassets0.assets.resS", // Unity
	"games/game.win", // GameMaker Studio
	"index.lua", // LuaPlayer Plus Vita
    "main.lua", // LifeLua
	"game.apk", // YoYo Loader
	"game_data/game.pck" // Godot
};

// Grabs every icon for a platform in one request/extract instead of one
// HTTP round-trip per missing icon - the difference between a handful of
// requests and thousands on a fresh install or catalog switch, where
// virtually every icon is "missing". indexing=true on extract_zip_file
// shards into <shard>/<file> the same way the per-icon path does and
// rewrites icons.db to match, so this is only meant for populating from
// (near-)empty, not for topping up a handful of new icons - the per-icon
// loop stays for that. Returns false (falls back to the per-icon loop)
// if the catalog doesn't publish this zip, or the download/extract fails.
static bool download_icons_bulk(bool is_psp) {
	char *zip_url = is_psp ? CATALOG_ICONS_PSP_ZIP : CATALOG_ICONS_VITA_ZIP;
	if (!zip_url[0])
		return false;
	if (!download_file(zip_url, "Downloading icons"))
		return false;
	SceIoStat st;
	if (sceIoGetstat(TEMP_DOWNLOAD_NAME, &st) < 0 || st.st_size == 0) {
		sceIoRemove(TEMP_DOWNLOAD_NAME);
		return false;
	}
	// Both platforms' icons live under the same local "icons/" folder -
	// icons_psp/ is a server-side publish path (and the CATALOG_PSP_ICON_FMT
	// download URL) only, never a local one; main.cpp's texture loader and
	// the per-icon download loop both always read/write "icons/" regardless
	// of platform, so this has to match or bulk-downloaded PSP icons end up
	// somewhere nothing ever looks.
	char icons_dir[288];
	sprintf(icons_dir, "%sicons/", catalog_dir);
	// Keeps the background icons downloader from appending to icons.db meanwhile.
	lock_foreground_network();
	bool ok = extract_zip_file(TEMP_DOWNLOAD_NAME, icons_dir, true, false);
	unlock_foreground_network();
	sceIoRemove(TEMP_DOWNLOAD_NAME);
	return ok;
}

static void populate_titleid_clashes(AppSelection *head) {
	robin_hood::unordered_flat_map<std::string, AppSelection *> previous;
	for (AppSelection *app = head; app; app = app->next) {
		AppSelection *&prev = previous[app->titleid];
		app->next_clash = nullptr;
		app->prev_clash = prev;
		if (prev) {
			prev->next_clash = app;
		}
		prev = app;
	}
}

static std::string filesystem_key(const char *name) {
	std::string key(name);
	for (char &c : key) {
		if (c >= 'A' && c <= 'Z') {
			c += 'a' - 'A';
		}
	}
	return key;
}

class InstalledDirectories {
	robin_hood::unordered_flat_set<std::string> names;
	bool complete = false;
public:
	explicit InstalledDirectories(const char *path) {
		SceUID dir = sceIoDopen(path);
		if (dir < 0) {
			return;
		}
		int result;
		do {
			SceIoDirent entry;
			result = sceIoDread(dir, &entry);
			if (result > 0 && SCE_S_ISDIR(entry.d_stat.st_mode)) {
				names.insert(filesystem_key(entry.d_name));
			}
		} while (result > 0);
		complete = result == 0;
		sceIoDclose(dir);
	}

	bool may_contain(const char *name) const {
		// PSP folders can be nested (e.g. "2124/%__SCE__2124"), only the first
		// path component is listed here.
		std::string key = filesystem_key(name);
		return !complete || names.count(key.substr(0, key.find('/'))) != 0;
	}
};

struct CachedChecksum {
	bool present = false;
	char hash[33] = {};
};

using ChecksumCache = robin_hood::unordered_flat_map<std::string, CachedChecksum>;

static bool checksum_match(const char *hash_fname, const char *fname, AppSelection *node,
	uint8_t type, ChecksumCache &cache) {
	auto insertion = cache.emplace(filesystem_key(hash_fname), CachedChecksum());
	CachedChecksum &actual = insertion.first->second;
	if (insertion.second) {
		SceUID f = sceIoOpen(hash_fname, SCE_O_RDONLY, 0777);
		if (f >= 0) {
			int bytes = sceIoRead(f, actual.hash, 32);
			sceIoClose(f);
			actual.present = bytes == 32;
		}
		if (!actual.present) {
			if (type != AUXILIARY_FILE) {
				f = sceIoOpen(fname, SCE_O_RDONLY, 0777);
			} else {
				char aux_fname[256];
				for (const char *candidate : aux_main_files) {
					sprintf(aux_fname, "ux0:app/%s/%s", node->titleid, candidate);
					f = sceIoOpen(aux_fname, SCE_O_RDONLY, 0777);
					if (f >= 0) {
						break;
					}
				}
			}
			if (f >= 0) {
				calculate_md5(f, actual.hash);
				actual.present = true;
				SceUID hash_file = sceIoOpen(hash_fname, SCE_O_WRONLY | SCE_O_TRUNC | SCE_O_CREAT, 0777);
				if (hash_file >= 0) {
					sceIoWrite(hash_file, actual.hash, 32);
					sceIoClose(hash_file);
				}
			}
		}
	}
	const char *expected = type == AUXILIARY_FILE ? node->aux_hash : node->hash;
	node->state = !actual.present ? APP_UNTRACKED :
		(strncmp(actual.hash, expected, 32) ? APP_OUTDATED : APP_UPDATED);
	return actual.present;
}

static bool write_update_checksum(const char *path, const char *hash) {
	char checksum[32] = {};
	memcpy(checksum, hash, strnlen(hash, sizeof(checksum)));
	SceUID file = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	if (file < 0) {
		return false;
	}
	int written = sceIoWrite(file, checksum, sizeof(checksum));
	int closed = sceIoClose(file);
	return written == (int)sizeof(checksum) && closed >= 0;
}

bool tag_app_as_updated(AppSelection *app, bool is_psp) {
	char path[256];
	if (is_psp) {
		snprintf(path, sizeof(path), "%spspemu/PSP/GAME/%s/hash.vdb", pspemu_dev, app->folder);
	} else {
		snprintf(path, sizeof(path), "ux0:app/%s/hash.vdb", app->titleid);
	}
	if (!write_update_checksum(path, app->hash)) {
		return false;
	}
	if (!is_psp && app->aux_hash[0]) {
		snprintf(path, sizeof(path), "ux0:app/%s/aux_hash.vdb", app->titleid);
		if (!write_update_checksum(path, app->aux_hash)) {
			return false;
		}
	}
	app->state = APP_UPDATED;
	return true;
}

char *get_changelog(const char *file, char *id) {
	char *res = nullptr;
	SceUID f = sceIoOpen(file, SCE_O_RDONLY, 0777);
	if (f >= 0) {
		size_t len = sceIoLseek(f, 0, SCE_SEEK_END);
		sceIoLseek(f, 0, SCE_SEEK_SET);
		char *buffer = (char*)malloc(len + 1);
		sceIoRead(f, buffer, len);
		buffer[len] = 0;
		char *ptr = buffer;
		char *end, *end2;
		char cur_id[8];
		do {
			ptr = read_json_field(cur_id, ptr, "id");
			if (!strcmp(cur_id, id)) {
				ptr = get_value_from_json(res, ptr, "changelog", &res);
				if (res) {
					res = unescape(res);
				}
				break;
			}
		} while (ptr);
		sceIoClose(f);
		free(buffer);
	}
	return res;
}

static void read_icon_index(robin_hood::unordered_flat_set<std::string> &icons) {
	char icons_db_path[288];
	sprintf(icons_db_path, "%sicons.db", catalog_dir);
	// The background icons downloader appends to this same file.
	lock_foreground_network();
	int size = 0;
	SceUID f = sceIoOpen(icons_db_path, SCE_O_RDONLY, 0777);
	if (f >= 0) {
		size = sceIoRead(f, generic_mem_buffer, MEM_BUFFER_SIZE - 1);
		sceIoClose(f);
	}
	unlock_foreground_network();
	if (size <= 0) {
		return;
	}
	char *icons_text = (char *)generic_mem_buffer;
	icons_text[size] = 0;
	for (char *line = icons_text; line;) {
		char *end = strchr(line, '\n');
		if (end) {
			*end = 0;
		}
		size_t length = strlen(line);
		if (length && line[length - 1] == '\r') {
			line[length - 1] = 0;
		}
		char *slash = strrchr(line, '/');
		const char *name = slash ? slash + 1 : line;
		if (*name) {
			icons.insert(name);
		}
		line = end ? end + 1 : nullptr;
	}
}

// Lookups shared by both catalog parsers.
struct AppsParserState {
	InstalledDirectories installed;
	ChecksumCache checksums;
	robin_hood::unordered_flat_set<std::string> favorite_records;
	robin_hood::unordered_flat_set<std::string> blacklist;
	robin_hood::unordered_flat_set<std::string> hard_blacklist;

	explicit AppsParserState(bool is_psp) :
		installed(is_psp ? (std::string(pspemu_dev) + "pspemu/PSP/GAME").c_str() : "ux0:app") {
		for (const std::string &favorite : favorites) {
			favorite_records.insert(favorite);
		}
		if (!is_psp) {
			for (const std::string &title_id : daemon_blacklist) {
				blacklist.insert(title_id);
			}
			for (const char *title_id : hardcoded_daemon_blacklist) {
				hard_blacklist.insert(title_id);
			}
		}
	}

	uint8_t get_blacklist_state(const char *title_id) const {
		return hard_blacklist.count(title_id) ? APP_HARD_BLACKLISTED : (blacklist.count(title_id) ? APP_BLACKLISTED : APP_WHITELISTED);
	}

	void update_install_state(AppSelection *node, bool is_psp) {
		char fname[256], fname2[256];
		if (is_psp) {
			if (!node->folder[0] || !installed.may_contain(node->folder)) {
				return;
			}
			snprintf(fname, sizeof(fname), "%spspemu/PSP/GAME/%s/hash.vdb", pspemu_dev, node->folder);
			snprintf(fname2, sizeof(fname2), "%spspemu/PSP/GAME/%s/EBOOT.PBP", pspemu_dev, node->folder);
			checksum_match(fname, fname2, node, PSP_EXECUTABLE, checksums);
			return;
		}
		if (!installed.may_contain(node->titleid)) {
			return;
		}
		snprintf(fname, sizeof(fname), "ux0:app/%s/hash.vdb", node->titleid);
		snprintf(fname2, sizeof(fname2), "ux0:app/%s/eboot.bin", node->titleid);
		if (checksum_match(fname, fname2, node, VITA_EXECUTABLE, checksums) && node->aux_hash[0]) {
			snprintf(fname, sizeof(fname), "ux0:app/%s/aux_hash.vdb", node->titleid);
			checksum_match(fname, NULL, node, AUXILIARY_FILE, checksums);
		}
	}
};

// Some catalog entries have title ids padded with spaces.
static void trim_value(char *value) {
	char *start = value;
	while (isspace((unsigned char)*start)) {
		start++;
	}
	size_t len = strlen(start);
	while (len && isspace((unsigned char)start[len - 1])) {
		len--;
	}
	memmove(value, start, len);
	value[len] = 0;
}

static AppSelection *create_app_node() {
	AppSelection *node = (AppSelection *)calloc(1, sizeof(AppSelection));
	node->state = APP_UNTRACKED;
	node->review_score = -1.0f;
	strcpy(node->likes, "0");
	return node;
}

static char *load_apps_list(const char *file) {
	SceUID f = sceIoOpen(file, SCE_O_RDONLY, 0777);
	if (f < 0) {
		return nullptr;
	}
	size_t len = sceIoLseek(f, 0, SCE_SEEK_END);
	sceIoLseek(f, 0, SCE_SEEK_SET);
	char *buffer = (char *)malloc(len + 1);
	int read = sceIoRead(f, buffer, len);
	sceIoClose(f);
	buffer[read < 0 ? 0 : read] = 0;
	return buffer;
}

bool populate_apps_database(const char *file, bool is_psp) {
	// Burning on screen the parsing text dialog
	for (int i = 0; i < 3; i++) {
		draw_text_dialog("Parsing apps list", true, !is_psp);
	}
	char *buffer = load_apps_list(file);
	if (!buffer) {
		return false;
	}
	if (!strstr(buffer, "\"name\":")) {
		bool is_empty_catalog = strstr(buffer, "[]") != nullptr;
		free(buffer);
		return is_empty_catalog;
	}
	robin_hood::unordered_flat_set<std::string> indexed_icons;
	read_icon_index(indexed_icons);
	std::vector<std::string> missing_icons;
	std::vector<std::string> new_favorites;
	AppsParserState state(is_psp);

	bool has_likes_field = strstr(buffer, "\"likes\":") != nullptr;
	bool has_score_field = strstr(buffer, "\"score\":") != nullptr;
	bool has_ai_assisted_field = strstr(buffer, "\"ai_assisted\":") != nullptr;
	char *ptr = buffer;
	do {
		char name[128], version[64] = {}, smalldata[16] = {};
		ptr = read_json_field(name, ptr, "name");
		if (!ptr) {
			break;
		}
		AppSelection *node = create_app_node();
		ptr = read_json_field(node->icon, ptr, "icon");
		if (node->icon[0] && node->icon[1] && indexed_icons.insert(node->icon).second) {
			missing_icons.emplace_back(node->icon);
		}
		ptr = read_json_field(version, ptr, "version");
		node->nightly = !strcmp(version, "Nightly");
		ptr = read_json_field(node->author, ptr, "author");
		ptr = read_json_field(node->type, ptr, "type");
		ptr = read_json_field(node->id, ptr, "id");
		if (!is_psp && !strcmp(node->id, SELF_CATALOG_ID) && strlen(boot_params) == 0) { // NeoVitaDB Downloader, check if newer than running version
			char *catalog_ver = version;
			while (*catalog_ver && (*catalog_ver < '0' || *catalog_ver > '9')) catalog_ver++; // skip the tag prefix, e.g. "v2.9.0" -> "2.9.0", whatever its length
			char *catalog_dot = strchr(catalog_ver, '.');
			char *local_dot = strchr(VERSION, '.');
			if (catalog_dot && local_dot) {
				int catalog_major = atoi(catalog_ver), catalog_minor = atoi(catalog_dot + 1);
				int local_major = atoi(VERSION), local_minor = atoi(local_dot + 1);
				char *catalog_dot2 = strchr(catalog_dot + 1, '.');
				char *local_dot2 = strchr(local_dot + 1, '.');
				int catalog_patch = catalog_dot2 ? atoi(catalog_dot2 + 1) : 0;
				int local_patch = local_dot2 ? atoi(local_dot2 + 1) : 0;
				if (catalog_major > local_major ||
					(catalog_major == local_major && catalog_minor > local_minor) ||
					(catalog_major == local_major && catalog_minor == local_minor && catalog_patch > local_patch)) {
					update_detected = true;
					to_download = node;
				}
			}
		}
		ptr = read_json_field(node->date, ptr, "date");
		ptr = read_json_field(node->titleid, ptr, "titleid");
		trim_value(node->titleid);
		ptr = read_json_field(node->screenshots, ptr, "screenshots");
		ptr = get_value_from_json(node->desc, ptr, "long_description", &node->desc);
		node->desc = node->desc ? unescape(node->desc) : strdup("");
		ptr = read_json_field(node->downloads, ptr, "downloads");
		ptr = read_json_field(node->source_page, ptr, "source");
		ptr = read_json_field(node->release_page, ptr, "release_page");
		ptr = read_json_field(node->trailer, ptr, "trailer");
		ptr = read_json_field(node->size, ptr, "size");
		ptr = read_json_field(node->data_size, ptr, "data_size");
		ptr = read_json_field(node->hash, ptr, "hash");
		if (is_psp) {
			sprintf(node->type, "%d", atoi(node->type) - 10);
			node->favorites = !favorites_old_format && state.favorite_records.count(favorite_record(true, node->id)) != 0;
		} else {
			ptr = read_json_field(node->aux_hash, ptr, "hash2");
			node->blacklisted = state.get_blacklist_state(node->titleid);
			// Old format favorites are stored by titleid.
			node->favorites = state.favorite_records.count(favorites_old_format ? std::string(node->titleid) : favorite_record(false, node->id)) != 0;
			if (node->favorites && favorites_old_format) {
				new_favorites.push_back(favorite_record(false, node->id));
			}
		}
		ptr = get_value_from_json(node->requirements, ptr, "requirements", &node->requirements);
		if (node->requirements) {
			node->requirements = unescape(node->requirements);
		}
		ptr = read_json_field(smalldata, ptr, "trophies");
		node->trophies = atoi(smalldata);
		ptr = read_json_field(smalldata, ptr, "ai");
		bool is_vibecoded = atoi(smalldata) != 0;
		if (!is_psp && has_score_field) {
			ptr = read_json_field(smalldata, ptr, "score");
			node->score = atof(smalldata);
		}
		ptr = read_json_field(node->data_link, ptr, "data");
		node->has_data = strlen(node->data_link) > 5;
		ptr = read_json_field(node->url, ptr, "url");
		ptr = read_json_field(smalldata, ptr, "trusted");
		node->trusted = atoi(smalldata);
		ptr = read_json_field(node->folder, ptr, "folder");
		ptr = read_json_field(smalldata, ptr, "direct");
		node->direct = atoi(smalldata);
		ptr = read_json_field(node->added, ptr, "added");
		if (has_likes_field) {
			ptr = read_json_field(node->likes, ptr, "likes");
		}
		if (is_vibecoded) {
			node->ai = APP_VIBECODED;
		} else if (has_ai_assisted_field) {
			ptr = read_json_field(smalldata, ptr, "ai_assisted");
			node->ai = atoi(smalldata) ? APP_AI_ASSISTED : APP_HUMAN_MADE;
		} else {
			node->ai = APP_HUMAN_MADE;
		}
		state.update_install_state(node, is_psp);
		sprintf(node->name, "%s %s", name, version);
		if (is_psp) {
			node->next = psp_apps;
			psp_apps = node;
		} else {
			if (node->state == APP_OUTDATED) {
				if (strlen(boot_params) > 0 && !strcmp(boot_params, node->id))
					to_download = node;
			}
			node->next = apps;
			apps = node;
		}
	} while (ptr);
	free(buffer);

	if (favorites_old_format) {
		char favorites_path[288];
		sprintf(favorites_path, "%sfavorites.txt", catalog_dir);
		std::string serialized = ".";
		for (const std::string &favorite : new_favorites) {
			if (serialized.size() > 1) {
				serialized += ';';
			}
			serialized += favorite;
		}
		SceUID fd = sceIoOpen(favorites_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
		sceIoWrite(fd, serialized.data(), serialized.size());
		sceIoClose(fd);
		favorites_old_format = false;
		favorites = new_favorites;
	}

	if (!is_psp) {
		// Populate TitleID clashes
		populate_titleid_clashes(apps);
	}

	if (!update_detected && !missing_icons.empty()) {
		if (missing_icons.size() < 20 || !download_icons_bulk(is_psp)) {
			queue_app_icons(missing_icons, is_psp ? CATALOG_PSP_ICON_FMT : CATALOG_ICON_FMT);
		}
	}
	return true;
}

// Fields VitaDB leaves unset are serialized as null.
static void clear_null_value(char *value) {
	if (!strcmp(value, "null")) {
		value[0] = 0;
	}
}

bool populate_apps_database_vitadb_legacy(const char *file, bool is_psp) {
	// Burning on screen the parsing text dialog
	for (int i = 0; i < 3; i++) {
		draw_text_dialog("Parsing apps list", true, !is_psp);
	}
	char *buffer = load_apps_list(file);
	if (!buffer) {
		return false;
	}
	if (!strstr(buffer, "\"name\":")) {
		bool is_empty_catalog = strstr(buffer, "[]") != nullptr;
		free(buffer);
		return is_empty_catalog;
	}
	std::vector<std::string> missing_icons;
	AppsParserState state(is_psp);
	char *ptr = buffer;
	do {
		char name[128], version[64] = {}, smalldata[16] = {};
		ptr = read_json_field(name, ptr, "name");
		if (!ptr) {
			break;
		}
		AppSelection *node = create_app_node(); // "trusted", "direct", "added" and "likes" don't exist on this source
		ptr = read_json_field(node->icon, ptr, "icon");
		if (node->icon[0] && node->icon[1]) {
			char icon_path[384];
			sprintf(icon_path, "%sicons/%c%c/%s", catalog_dir, node->icon[0], node->icon[1], node->icon);
			SceIoStat icon_st;
			if (sceIoGetstat(icon_path, &icon_st) < 0) {
				missing_icons.emplace_back(node->icon);
			}
		}
		ptr = read_json_field(version, ptr, "version");
		node->nightly = !strcmp(version, "Nightly");
		ptr = read_json_field(node->author, ptr, "author");
		ptr = read_json_field(node->type, ptr, "type");
		ptr = read_json_field(node->id, ptr, "id");
		ptr = read_json_field(node->date, ptr, "date");
		ptr = read_json_field(node->titleid, ptr, "titleid");
		trim_value(node->titleid);
		ptr = read_json_field(node->screenshots, ptr, "screenshots");
		ptr = get_value_from_json(node->desc, ptr, "long_description", &node->desc);
		node->desc = node->desc ? unescape(node->desc) : strdup("");
		ptr = read_json_field(node->downloads, ptr, "downloads");
		ptr = read_json_field(node->source_page, ptr, "source");
		ptr = read_json_field(node->release_page, ptr, "release_page");
		ptr = read_json_field(node->trailer, ptr, "trailer");
		ptr = read_json_field(node->size, ptr, "size");
		ptr = read_json_field(node->data_size, ptr, "data_size");
		ptr = read_json_field(node->hash, ptr, "hash");
		clear_null_value(node->hash);
		node->favorites = state.favorite_records.count(favorite_record(is_psp, node->id)) != 0;
		if (is_psp) {
			sprintf(node->type, "%d", atoi(node->type) - 10);
			sprintf(node->folder, "%d", atoi(node->id));
		} else {
			ptr = read_json_field(node->aux_hash, ptr, "hash2");
			clear_null_value(node->aux_hash);
			node->blacklisted = state.get_blacklist_state(node->titleid);
		}
		state.update_install_state(node, is_psp);
		ptr = get_value_from_json(node->requirements, ptr, "requirements", &node->requirements);
		if (node->requirements) {
			node->requirements = unescape(node->requirements);
		}
		ptr = read_json_field(smalldata, ptr, "trophies");
		node->trophies = atoi(smalldata);
		// "tags" skipped, unused by the client.
		ptr = read_json_field(smalldata, ptr, "ai");
		node->ai = atoi(smalldata); // Same values as APP_HUMAN_MADE/APP_AI_ASSISTED/APP_VIBECODED
		// "score" skipped - no on-device equivalent for this source.
		if (!is_psp) {
			ptr = read_json_field(smalldata, ptr, "review_score");
			if (ptr && strcmp(smalldata, "null")) {
				float review_score = atof(smalldata);
				if (std::isfinite(review_score) && review_score >= 0.0f && review_score <= 100.0f) {
					node->review_score = review_score;
				}
			}
			ptr = read_json_field(smalldata, ptr, "review_count");
			node->review_count = ptr ? atoi(smalldata) : 0;
		}
		ptr = read_json_field(node->url, ptr, "url");
		ptr = read_json_field(node->data_link, ptr, "data");
		node->has_data = strlen(node->data_link) > 5;
		sprintf(node->name, "%s %s", name, version);
		if (is_psp) {
			node->next = psp_apps;
			psp_apps = node;
		} else {
			if (node->state == APP_OUTDATED) {
				if (strlen(boot_params) > 0 && !strcmp(boot_params, node->id))
					to_download = node;
			}
			node->next = apps;
			apps = node;
		}
	} while (ptr);
	free(buffer);

	if (!is_psp) {
		populate_titleid_clashes(apps);
	}

	if (!update_detected) {
		queue_app_icons(missing_icons, is_psp ? CATALOG_PSP_ICON_FMT : CATALOG_ICON_FMT);
	}
	return true;
}

void reset_apps_database(bool is_psp) {
	AppSelection *list = is_psp ? psp_apps : apps;
	while (list) {
		AppSelection *next = list->next; // next_clash/prev_clash point at other
		if (list->desc)                  // nodes already in this same list, so
			free(list->desc);            // walking via ->next only is safe -
		if (list->requirements)          // nothing here is a separate
			free(list->requirements);    // allocation freed more than once.
		free(list);
		list = next;
	}
	if (is_psp)
		psp_apps = nullptr;
	else
		apps = nullptr;
}

void populate_daemon_blacklist() {
	daemon_blacklist.clear();
	char blacklist_path[288];
	sprintf(blacklist_path, "%sdaemon_blacklist.txt", catalog_dir);
	SceUID fd = sceIoOpen(blacklist_path, SCE_O_RDONLY, 0777);
	if (fd >= 0) {
		uint64_t len = sceIoLseek(fd, 0, SCE_SEEK_END);
		sceIoLseek(fd, 0, SCE_SEEK_SET);
		char *buffer = (char *)malloc(len + 1);
		char *_buffer = buffer;
		sceIoRead(fd, buffer, len);
		buffer[len] = 0;
		sceIoClose(fd);
		for (int i = 0; i < len; i += 10) {
			buffer[9] = 0;
			daemon_blacklist.push_back(buffer);
			buffer += 10;
		}
		free(_buffer);
	}
}

void insert_daemon_blacklist(char *tid) {
	daemon_blacklist.push_back(tid);
	char blacklist_path[288];
	sprintf(blacklist_path, "%sdaemon_blacklist.txt", catalog_dir);
	SceUID fd = sceIoOpen(blacklist_path, SCE_O_WRONLY | SCE_O_CREAT, 0777);
	uint64_t len = sceIoLseek(fd, 0, SCE_SEEK_END);
	if (len > 0) {
		char buffer[12];
		sprintf(buffer, ";%s", tid);
		sceIoWrite(fd, buffer, 10);
	} else {
		sceIoWrite(fd, tid, 9);
	}
	sceIoClose(fd);
}

void remove_daemon_blacklist(char *tid) {
	if (daemon_blacklist.size() > 1) {
		char *buffer = (char *)malloc(daemon_blacklist.size() * 10 + 1);
		buffer[0] = 0;
		int idx = 0;
		int to_delete = 0;
		for (std::string& s : daemon_blacklist) {
			if (s == tid) {
				to_delete = idx;
			} else {
				strcat(buffer, s.c_str());
				strcat(buffer, ";");
			}
			idx++;
		}
		daemon_blacklist.erase(daemon_blacklist.begin() + to_delete);
		char blacklist_path[288];
		sprintf(blacklist_path, "%sdaemon_blacklist.txt", catalog_dir);
		SceUID fd = sceIoOpen(blacklist_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
		sceIoWrite(fd, buffer, daemon_blacklist.size() * 10 - 1);
		sceIoClose(fd);
		free(buffer);
	} else {
		daemon_blacklist.clear();
		char blacklist_path[288];
		sprintf(blacklist_path, "%sdaemon_blacklist.txt", catalog_dir);
		sceIoRemove(blacklist_path);
	}
}

void populate_favorites() {
	favorites.clear();
	char favorites_path[288];
	sprintf(favorites_path, "%sfavorites.txt", catalog_dir);
	SceUID fd = sceIoOpen(favorites_path, SCE_O_RDONLY, 0777);
	if (fd >= 0) {
		char is_old;
		sceIoRead(fd, &is_old, 1);
		if (is_old == '.') {
			uint64_t total_len = sceIoLseek(fd, 0, SCE_SEEK_END);
			sceIoLseek(fd, 1, SCE_SEEK_SET);
			uint64_t len = total_len > 0 ? total_len - 1 : 0; // exclude the marker byte already consumed above
			char *buffer = (char *)malloc(len + 1);
			char *_buffer = buffer;
			sceIoRead(fd, buffer, len);
			buffer[len] = 0;
			sceIoClose(fd);
			for (int i = 0; i < len; i += 6) {
				buffer[5] = 0;
				favorites.push_back(buffer);
				buffer += 6;
			}
			free(_buffer);
		} else {
			// Old format: needs to convert TitleIDs to MariaDB IDs
			favorites_old_format = true;
			uint64_t len = sceIoLseek(fd, 0, SCE_SEEK_END);
			sceIoLseek(fd, 0, SCE_SEEK_SET);
			char *buffer = (char *)malloc(len + 1);
			char *_buffer = buffer;
			sceIoRead(fd, buffer, len);
			buffer[len] = 0;
			sceIoClose(fd);
			for (int i = 0; i < len; i += 10) {
				buffer[9] = 0;
				favorites.push_back(buffer);
				buffer += 10;
			}
			free(_buffer);
		}
	}
}

void insert_favorites(char *tid, bool is_psp) {
	char record[6];
	sprintf(record, "%c%04d", is_psp ? 'P' : 'V', atoi(tid));
	favorites.push_back(record);
	char favorites_path[288];
	sprintf(favorites_path, "%sfavorites.txt", catalog_dir);
	SceUID fd = sceIoOpen(favorites_path, SCE_O_WRONLY | SCE_O_CREAT, 0777);
	uint64_t len = sceIoLseek(fd, 0, SCE_SEEK_END);
	if (len > 0) {
		char buffer[8];
		sprintf(buffer, ";%s", record);
		sceIoWrite(fd, buffer, 6);
	} else {
		sceIoWrite(fd, ".", 1);
		sceIoWrite(fd, record, 5);
	}
	sceIoClose(fd);
}

void remove_favorites(char *tid, bool is_psp) {
	if (favorites.size() > 1) {
		char record[6];
		sprintf(record, "%c%04d", is_psp ? 'P' : 'V', atoi(tid));
		char *buffer = (char *)malloc(favorites.size() * 6 + 1);
		buffer[0] = '.';
		buffer[1] = 0;
		int idx = 0;
		int to_delete = 0;
		for (std::string& s : favorites) {
			if (s == record) {
				to_delete = idx;
			} else {
				strcat(buffer, s.c_str());
				strcat(buffer, ";");
			}
			idx++;
		}
		favorites.erase(favorites.begin() + to_delete);
		char favorites_path[288];
		sprintf(favorites_path, "%sfavorites.txt", catalog_dir);
		SceUID fd = sceIoOpen(favorites_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
		sceIoWrite(fd, buffer, favorites.size() * 6);
		sceIoClose(fd);
		free(buffer);
	} else {
		favorites.clear();
		char favorites_path[288];
		sprintf(favorites_path, "%sfavorites.txt", catalog_dir);
		sceIoRemove(favorites_path);
	}
}

void sort_apps_list(AppSelection **start, int sort_idx) {
	// Checking for empty list
	if (!start || !*start) {
		return;
	}

	std::vector<AppSelection *> sorted;
	for (AppSelection *app = *start; app; app = app->next) {
		sorted.push_back(app);
		if (sort_idx == SORT_APPS_MOST_DOWNLOADED || sort_idx == SORT_APPS_LEAST_DOWNLOADED) {
			app->sort_key = strtoll(app->downloads, nullptr, 10);
		} else if (sort_idx == SORT_APPS_SMALLEST || sort_idx == SORT_APPS_LARGEST) {
			app->sort_key = strtoll(app->size, nullptr, 10) + strtoll(app->data_size, nullptr, 10);
		} else if ((sort_idx == SORT_APPS_HIGHEST_SCORE || sort_idx == SORT_APPS_LOWEST_SCORE) && std::isnan(app->score)) {
			app->score = 0.0f;
		}
	}
	std::stable_sort(sorted.begin(), sorted.end(), [sort_idx](const AppSelection *a, const AppSelection *b) {
		switch (sort_idx) {
		case SORT_APPS_RECENTLY_ADDED:
			return strcasecmp(a->added, b->added) > 0;
		case SORT_APPS_NEWEST:
			return strcasecmp(a->date, b->date) > 0;
		case SORT_APPS_OLDEST:
			return strcasecmp(a->date, b->date) < 0;
		case SORT_APPS_A_Z:
			return strcasecmp(a->name, b->name) < 0;
		case SORT_APPS_Z_A:
			return strcasecmp(a->name, b->name) > 0;
		case SORT_APPS_MOST_DOWNLOADED:
		case SORT_APPS_LARGEST:
			return a->sort_key > b->sort_key;
		case SORT_APPS_LEAST_DOWNLOADED:
		case SORT_APPS_SMALLEST:
			return a->sort_key < b->sort_key;
		case SORT_APPS_HIGHEST_SCORE:
			return a->score > b->score;
		case SORT_APPS_LOWEST_SCORE:
			return a->score < b->score;
		case SORT_APPS_HIGHEST_REVIEWERS_SCORE:
		case SORT_APPS_LOWEST_REVIEWERS_SCORE: {
			// Missing review scores always come last, regardless of direction.
			const bool a_reviewed = a->review_count > 0 && std::isfinite(a->review_score) && a->review_score >= 0.0f && a->review_score <= 100.0f;
			const bool b_reviewed = b->review_count > 0 && std::isfinite(b->review_score) && b->review_score >= 0.0f && b->review_score <= 100.0f;
			if (a_reviewed != b_reviewed) {
				return a_reviewed;
			}
			if (!a_reviewed) {
				return false;
			}
			return sort_idx == SORT_APPS_HIGHEST_REVIEWERS_SCORE ? a->review_score > b->review_score : a->review_score < b->review_score;
		}
		default:
			return false;
		}
	});
	*start = sorted.front();
	for (size_t i = 1; i < sorted.size(); ++i) {
		sorted[i - 1]->next = sorted[i];
	}
	sorted.back()->next = nullptr;
}

void populate_themes_database(const char *file) {
	sceIoMkdir("ux0:data/NeoVitaDB/themes", 0777);
	// Burning on screen the parsing text dialog
	for (int i = 0; i < 3; i++) {
		draw_text_dialog("Parsing themes list", true, false);
	}
	SceUID f = sceIoOpen(file, SCE_O_RDONLY, 0777);
	if (f >= 0) {
		uint32_t missing_previews_num = 0;
		ThemeSelection *missing_previews[2048];
		
		size_t len = sceIoLseek(f, 0, SCE_SEEK_END);
		sceIoLseek(f, 0, SCE_SEEK_SET);
		char *buffer = (char*)malloc(len + 1);
		sceIoRead(f, buffer, len);
		buffer[len] = 0;
		char *ptr = buffer;
		char *end, *end2;
		do {
			char name[128], fname[256];
			SceIoStat st;
			ptr = read_json_field(name, ptr, "name");
			//printf("parsing %s\n", name);
			if (!ptr) {
				break;
			}
			ThemeSelection *node = (ThemeSelection*)malloc(sizeof(ThemeSelection));
			sprintf(fname, "ux0:data/NeoVitaDB/previews/%s.png", name);
			if (sceIoGetstat(fname, &st) < 0) {
				missing_previews[missing_previews_num++] = node;
			}
			node->desc = nullptr;
			node->shuffle = false;
			node->search_filtered = false;
			strcpy(node->name, name);
			sprintf(fname, "ux0:data/NeoVitaDB/themes/%s/theme.ini", node->name);
			
			if (sceIoGetstat(fname, &st) >= 0) {
				node->state = APP_UPDATED;
			} else {
				node->state = APP_UNTRACKED;
			}
			ptr = read_json_field(node->author, ptr, "author");
			//printf("%s\n", node->author);
			ptr = get_value_from_json(node->desc, ptr, "description", &node->desc);
			//printf("%s\n", node->desc);
			ptr = read_json_field(node->credits, ptr, "credits");
			//printf("%s\n", node->credits);
			ptr = read_json_field(node->bg_type, ptr, "bg_type");
			//printf("%s\n", node->bg_type);
			ptr = read_json_field(node->has_music, ptr, "has_music");
			//printf("%s\n", node->has_music);
			ptr = read_json_field(node->has_font, ptr, "has_font");
			//printf("%s\n", node->has_font);
			node->next = themes;
			themes = node;
		} while (ptr);
		sceIoClose(f);
		free(buffer);
		
		// Downloading missing previews
		for (int i = 0; i < missing_previews_num; i++) {
			char download_link[512];
			sprintf(download_link, "https://github.com/CatoTheYounger97/vitaDB_themes/raw/main/previews/%s.png", missing_previews[i]->name);
			download_file(download_link, "Downloading missing previews", false, i + 1, missing_previews_num);
			sprintf(download_link, "ux0:data/NeoVitaDB/previews/%s.png", missing_previews[i]->name);
			sceIoRename(TEMP_DOWNLOAD_NAME, download_link);
		}
	}
	//printf("finished parsing\n");
}



void sort_themes_list(ThemeSelection **start, int sort_idx) {
	// Checking for empty list
	if (start == NULL || *start == NULL) {
		return;
	}

	std::vector<ThemeSelection *> sorted;
	for (ThemeSelection *theme = *start; theme; theme = theme->next) {
		sorted.push_back(theme);
	}
	std::stable_sort(sorted.begin(), sorted.end(), [sort_idx](const ThemeSelection *a, const ThemeSelection *b) {
		int order = strcasecmp(a->name, b->name);
		return sort_idx == SORT_THEMES_A_Z ? order < 0 : order > 0;
	});
	*start = sorted.front();
	for (size_t i = 1; i < sorted.size(); ++i) {
		sorted[i - 1]->next = sorted[i];
	}
	sorted.back()->next = nullptr;
}
