#include <obs-module.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("rnp-by-dobidik", "en-US")

namespace fs = std::filesystem;

struct rnp_source {
	obs_source_t *source = nullptr;
	obs_source_t *text_source = nullptr;

	std::string retroarch_address = "127.0.0.1:55355";
	std::string playlists_folder = "C:\\RetroArch\\playlists";
	obs_data_t *font = nullptr;

	std::thread worker;
	std::atomic<bool> stop{false};

	std::mutex mutex;
	std::string current_text;
	std::string last_text;
};

struct retroarch_status {
	bool has_game = false;
	std::string game_basename;
	std::string crc32;
};

static std::string trim(const std::string &s)
{
	const auto start = s.find_first_not_of(" \t\r\n");
	if (start == std::string::npos)
		return "";
	const auto end = s.find_last_not_of(" \t\r\n");
	return s.substr(start, end - start + 1);
}

static std::string lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
		return static_cast<char>(std::tolower(c));
	});
	return s;
}

static std::string upper(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
		return static_cast<char>(std::toupper(c));
	});
	return s;
}

static std::string normalize_crc(std::string crc)
{
	crc = trim(crc);
	auto pos = crc.find("|crc");
	if (pos != std::string::npos)
		crc = crc.substr(0, pos);
	pos = crc.find("crc32=");
	if (pos != std::string::npos)
		crc = crc.substr(pos + 6);
	return upper(trim(crc));
}

static std::string stem_lower(const std::string &path)
{
	try {
		return lower(fs::path(path).stem().u8string());
	} catch (...) {
		return lower(path);
	}
}

static std::string clean_game_name(const std::string &basename)
{
	std::string name;
	try {
		name = fs::path(basename).stem().u8string();
	} catch (...) {
		name = basename;
	}

	std::replace(name.begin(), name.end(), '_', ' ');
	name = std::regex_replace(name, std::regex(R"(\s*\[[^\]]*\])"), "");
	name = std::regex_replace(name, std::regex(R"(\s*\([^\)]*\))"), "");
	name = std::regex_replace(name, std::regex(R"(\s+)"), " ");
	return trim(name);
}

static std::string json_unescape(std::string value)
{
	std::string out;
	out.reserve(value.size());
	for (size_t i = 0; i < value.size(); ++i) {
		if (value[i] == '\\' && i + 1 < value.size()) {
			char n = value[++i];
			switch (n) {
			case 'n': out.push_back('\n'); break;
			case 'r': out.push_back('\r'); break;
			case 't': out.push_back('\t'); break;
			case '"': out.push_back('"'); break;
			case '\\': out.push_back('\\'); break;
			default: out.push_back(n); break;
			}
		} else {
			out.push_back(value[i]);
		}
	}
	return out;
}

static std::string get_json_string_field(const std::string &object, const std::string &key)
{
	std::regex rx("\\\"" + key + "\\\"\\s*:\\s*\\\"((?:\\\\.|[^\\\"\\\\])*)\\\"");
	std::smatch m;
	if (std::regex_search(object, m, rx))
		return json_unescape(m[1].str());
	return "";
}

static std::vector<std::string> read_playlist_objects(const fs::path &file)
{
	std::ifstream in(file, std::ios::binary);
	if (!in.is_open())
		return {};

	std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	std::vector<std::string> objects;

	// RetroArch .lpl is JSON-like. Playlist items are flat objects, so this is enough for labels/path/crc32.
	std::regex object_rx(R"(\{[^\{\}]*\})");
	for (auto it = std::sregex_iterator(text.begin(), text.end(), object_rx); it != std::sregex_iterator(); ++it)
		objects.push_back(it->str());

	return objects;
}

static std::string find_title_in_playlists(const std::string &folder, const std::string &game_basename, const std::string &crc32)
{
	if (folder.empty())
		return "";

	fs::path playlist_dir(folder);
	if (!fs::exists(playlist_dir) || !fs::is_directory(playlist_dir))
		return "";

	std::string wanted_crc = normalize_crc(crc32);
	std::string wanted_stem = stem_lower(game_basename);
	std::vector<fs::path> playlists;

	try {
		for (const auto &entry : fs::directory_iterator(playlist_dir)) {
			if (entry.is_regular_file() && entry.path().extension() == ".lpl")
				playlists.push_back(entry.path());
		}
	} catch (...) {
		return "";
	}

	if (!wanted_crc.empty()) {
		for (const auto &file : playlists) {
			for (const auto &object : read_playlist_objects(file)) {
				std::string item_crc = normalize_crc(get_json_string_field(object, "crc32"));
				if (item_crc == wanted_crc) {
					std::string label = get_json_string_field(object, "label");
					if (label.empty())
						label = get_json_string_field(object, "name");
					if (!label.empty())
						return label;
				}
			}
		}
	}

	for (const auto &file : playlists) {
		for (const auto &object : read_playlist_objects(file)) {
			std::string path = get_json_string_field(object, "path");
			if (!path.empty() && stem_lower(path) == wanted_stem) {
				std::string label = get_json_string_field(object, "label");
				if (label.empty())
					label = get_json_string_field(object, "name");
				if (!label.empty())
					return label;
			}
		}
	}

	return "";
}

static void split_address(const std::string &address, std::string &host, int &port)
{
	host = "127.0.0.1";
	port = 55355;

	std::string value = trim(address);
	if (value.empty())
		return;

	auto colon = value.rfind(':');
	if (colon == std::string::npos) {
		host = value;
		return;
	}

	host = value.substr(0, colon);
	try {
		port = std::stoi(value.substr(colon + 1));
	} catch (...) {
		port = 55355;
	}
}

#ifdef _WIN32
static void ensure_winsock()
{
	static bool initialized = false;
	if (!initialized) {
		WSADATA data;
		WSAStartup(MAKEWORD(2, 2), &data);
		initialized = true;
	}
}
#endif

static std::string retroarch_get_status(const std::string &address)
{
#ifdef _WIN32
	ensure_winsock();

	std::string host;
	int port;
	split_address(address, host, port);

	SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock == INVALID_SOCKET)
		return "";

	DWORD timeout_ms = 1000;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));

	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<u_short>(port));
	if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
		closesocket(sock);
		return "";
	}

	const char *cmd = "GET_STATUS";
	sendto(sock, cmd, static_cast<int>(strlen(cmd)), 0, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));

	char buffer[4096] = {};
	int received = recvfrom(sock, buffer, sizeof(buffer) - 1, 0, nullptr, nullptr);
	closesocket(sock);

	if (received <= 0)
		return "";
	buffer[received] = '\0';
	return trim(buffer);
#else
	UNUSED_PARAMETER(address);
	return "";
#endif
}

static retroarch_status parse_retroarch_status(const std::string &raw)
{
	retroarch_status out;
	if (raw.empty() || raw.find("CONTENTLESS") != std::string::npos)
		return out;

	std::regex rx(R"(GET_STATUS\s+(PLAYING|PAUSED)\s+(.+),crc32=([0-9A-Fa-f]+))");
	std::smatch m;
	if (!std::regex_search(raw, m, rx))
		return out;

	std::string before_crc = m[2].str();
	std::string game_basename = before_crc;
	auto comma = before_crc.find(',');
	if (comma != std::string::npos)
		game_basename = before_crc.substr(comma + 1);

	out.has_game = true;
	out.game_basename = trim(game_basename);
	out.crc32 = normalize_crc(m[3].str());
	return out;
}

static void set_current_text(rnp_source *ctx, const std::string &text)
{
	std::lock_guard<std::mutex> lock(ctx->mutex);
	ctx->current_text = text;
}

static std::string get_current_text(rnp_source *ctx)
{
	std::lock_guard<std::mutex> lock(ctx->mutex);
	return ctx->current_text;
}

static void worker_loop(rnp_source *ctx)
{
	while (!ctx->stop.load()) {
		retroarch_status status = parse_retroarch_status(retroarch_get_status(ctx->retroarch_address));
		std::string title;

		if (status.has_game) {
			title = find_title_in_playlists(ctx->playlists_folder, status.game_basename, status.crc32);
			if (title.empty())
				title = clean_game_name(status.game_basename);
		}

		set_current_text(ctx, title);

		for (int i = 0; i < 20 && !ctx->stop.load(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
}

static void create_text_source(rnp_source *ctx)
{
	if (ctx->text_source) {
		obs_source_release(ctx->text_source);
		ctx->text_source = nullptr;
	}

	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "text", "");
	if (ctx->font)
		obs_data_set_obj(settings, "font", ctx->font);

	ctx->text_source = obs_source_create_private("text_gdiplus_v2", "RNP by dobidik internal text", settings);
	if (!ctx->text_source)
		ctx->text_source = obs_source_create_private("text_gdiplus", "RNP by dobidik internal text", settings);

	obs_data_release(settings);
}

static const char *rnp_get_name(void *)
{
	return obs_module_text("RNPByDobidik");
}

static void rnp_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "retroarch_address", "127.0.0.1:55355");
	obs_data_set_default_string(settings, "playlists_folder", "C:\\RetroArch\\playlists");

	obs_data_t *font = obs_data_create();
	obs_data_set_string(font, "face", "Arial");
	obs_data_set_int(font, "size", 72);
	obs_data_set_int(font, "flags", 0);
	obs_data_set_string(font, "style", "Regular");
	obs_data_set_default_obj(settings, "font", font);
	obs_data_release(font);
}

static obs_properties_t *rnp_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(props, "retroarch_address", obs_module_text("RetroArchAddress"), OBS_TEXT_DEFAULT);
	obs_properties_add_path(props, "playlists_folder", obs_module_text("PlaylistsFolder"), OBS_PATH_DIRECTORY, nullptr, nullptr);
	obs_properties_add_font(props, "font", obs_module_text("Font"));
	return props;
}

static void rnp_update(void *data, obs_data_t *settings)
{
	auto *ctx = static_cast<rnp_source *>(data);
	ctx->retroarch_address = obs_data_get_string(settings, "retroarch_address");
	ctx->playlists_folder = obs_data_get_string(settings, "playlists_folder");

	obs_data_t *new_font = obs_data_get_obj(settings, "font");
	if (new_font) {
		if (ctx->font)
			obs_data_release(ctx->font);
		ctx->font = new_font;
	}

	if (!ctx->text_source)
		create_text_source(ctx);
}

static void *rnp_create(obs_data_t *settings, obs_source_t *source)
{
	auto *ctx = new rnp_source();
	ctx->source = source;

	rnp_update(ctx, settings);
	create_text_source(ctx);

	ctx->worker = std::thread(worker_loop, ctx);
	return ctx;
}

static void rnp_destroy(void *data)
{
	auto *ctx = static_cast<rnp_source *>(data);
	ctx->stop.store(true);
	if (ctx->worker.joinable())
		ctx->worker.join();

	if (ctx->text_source)
		obs_source_release(ctx->text_source);
	if (ctx->font)
		obs_data_release(ctx->font);
	delete ctx;
}

static void rnp_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	auto *ctx = static_cast<rnp_source *>(data);
	if (!ctx->text_source)
		return;

	std::string text = get_current_text(ctx);
	if (text != ctx->last_text) {
		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "text", text.c_str());
		if (ctx->font)
			obs_data_set_obj(settings, "font", ctx->font);
		obs_source_update(ctx->text_source, settings);
		obs_data_release(settings);
		ctx->last_text = text;
	}
}

static void rnp_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	auto *ctx = static_cast<rnp_source *>(data);
	if (ctx->text_source)
		obs_source_video_render(ctx->text_source);
}

static uint32_t rnp_width(void *data)
{
	auto *ctx = static_cast<rnp_source *>(data);
	return ctx->text_source ? obs_source_get_width(ctx->text_source) : 1;
}

static uint32_t rnp_height(void *data)
{
	auto *ctx = static_cast<rnp_source *>(data);
	return ctx->text_source ? obs_source_get_height(ctx->text_source) : 1;
}

static obs_source_info rnp_source_info = {};

bool obs_module_load(void)
{
	rnp_source_info.id = "rnp_by_dobidik_source";
	rnp_source_info.type = OBS_SOURCE_TYPE_INPUT;
	rnp_source_info.output_flags = OBS_SOURCE_VIDEO;
	rnp_source_info.get_name = rnp_get_name;
	rnp_source_info.create = rnp_create;
	rnp_source_info.destroy = rnp_destroy;
	rnp_source_info.get_width = rnp_width;
	rnp_source_info.get_height = rnp_height;
	rnp_source_info.get_defaults = rnp_defaults;
	rnp_source_info.get_properties = rnp_properties;
	rnp_source_info.update = rnp_update;
	rnp_source_info.video_tick = rnp_tick;
	rnp_source_info.video_render = rnp_render;

	obs_register_source(&rnp_source_info);
	blog(LOG_INFO, "RNP by dobidik loaded");
	return true;
}

const char *obs_module_description(void)
{
	return "RNP by dobidik - RetroArch Now Playing source";
}
