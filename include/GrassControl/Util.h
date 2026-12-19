#pragma once

namespace GrassControl::Util
{
	namespace Files
	{
		// Use logical paths to preserve mod-manager mappings
		inline std::filesystem::path GamePath(const std::filesystem::path& relative)
		{
			static const auto root = [] {
				std::wstring executable(260, L'\0');

				while (true) {
					const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
					if (length == 0) {
						throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Cannot locate the game executable");
					}

					if (length < executable.size()) {
						executable.resize(length);
						return std::filesystem::path(executable).parent_path();
					}

					if (executable.size() >= 32768) {
						throw std::system_error(std::make_error_code(std::errc::filename_too_long), "Game executable path is too long");
					}

					executable.resize(std::min<std::size_t>(executable.size() * 2, 32768));
				}
			}();

			return (root / relative).lexically_normal().make_preferred();
		}

		std::string PathForLog(const std::filesystem::path& path);

		bool ReadText(const std::filesystem::path& path, std::string& text, std::error_code& error);

		bool CreateText(const std::filesystem::path& path, std::string_view text, std::error_code& error);

		bool UpdateText(const std::filesystem::path& path, const std::function<bool(std::string&)>& update, std::error_code& error);

		bool LoadIni(std::string_view contents, CSimpleIniA& ini);

		bool IsMissing(const std::error_code& error);

		void SortUniquePaths(std::vector<std::filesystem::path>& paths);

		std::vector<std::filesystem::path> ObjectConfigs();
	}

	inline std::string_view TrimView(std::string_view value)
	{
		constexpr auto whitespace = " \t\r\n\v\f\"";
		const auto first = value.find_first_not_of(whitespace);
		if (first == std::string_view::npos) {
			return {};
		}

		return value.substr(first, value.find_last_not_of(whitespace) - first + 1);
	}

	struct FormSpec
	{
		std::uint32_t id;
		std::string filename;
	};

	inline std::optional<FormSpec> ParseFormSpec(std::string_view value)
	{
		value = TrimView(value);
		const auto separator = value.find(':');
		if (separator == std::string_view::npos) {
			return std::nullopt;
		}

		auto idText = TrimView(value.substr(0, separator));
		const auto filename = TrimView(value.substr(separator + 1));
		if (idText.starts_with("0x") || idText.starts_with("0X")) {
			idText.remove_prefix(2);
		}

		if (idText.empty() || filename.empty()) {
			return std::nullopt;
		}

		std::uint32_t id = 0;
		const auto [end, error] = std::from_chars(idText.data(), idText.data() + idText.size(), id, 16);
		if (error != std::errc{} || end != idText.data() + idText.size()) {
			return std::nullopt;
		}

		return FormSpec{ id, std::string(filename) };
	}

	inline std::optional<unsigned> ParseCollisionLayer(std::string_view value)
	{
		if (value.empty()) {
			return std::nullopt;
		}

		unsigned layer = 0;
		const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), layer);
		if (error != std::errc{} || end != value.data() + value.size() || layer >= 64) {
			return std::nullopt;
		}

		return layer;
	}

	inline RE::NiPoint3 ToPoint3(const RE::hkVector4& vector) noexcept
	{
		return { vector.quad.m128_f32[0], vector.quad.m128_f32[1], vector.quad.m128_f32[2] };
	}

	inline RE::hkTransform IdentityHkTransform() noexcept
	{
		RE::hkTransform transform{};
		transform.rotation.col0 = RE::hkVector4(1, 0, 0, 0);
		transform.rotation.col1 = RE::hkVector4(0, 1, 0, 0);
		transform.rotation.col2 = RE::hkVector4(0, 0, 1, 0);
		transform.translation = RE::hkVector4(0, 0, 0, 1);

		return transform;
	}

	struct WorldCellKey
	{
		RE::FormID world = 0;
		int x = 0;
		int y = 0;

		bool operator==(const WorldCellKey&) const = default;

		struct Hash
		{
			std::size_t operator()(const WorldCellKey& key) const noexcept
			{
				const auto world = std::uint64_t(key.world) << 32;
				const auto x = std::uint64_t(std::uint16_t(key.x)) << 16;
				const auto y = std::uint16_t(key.y);
				return std::hash<std::uint64_t>()(world | x | y);
			}
		};
	};

	inline constexpr std::uint32_t PackCellCoords(int x, int y) noexcept
	{
		return (static_cast<std::uint32_t>(static_cast<std::uint16_t>(x)) << 16) | static_cast<std::uint16_t>(y);
	}

	inline constexpr std::uint64_t PackCellKey64(int x, int y) noexcept
	{
		return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(y);
	}

	inline constexpr std::uint64_t PackWorldCell(RE::FormID world, int x, int y) noexcept
	{
		return (static_cast<std::uint64_t>(world) << 32) | PackCellCoords(x, y);
	}

	enum class EvictionOrder
	{
		Fifo,
		Lru
	};

	template <class K, class V, EvictionOrder Order = EvictionOrder::Lru, class Hash = std::hash<K>>
	class EvictingCache
	{
	public:
		V* Find(const K& key)
		{
			const auto it = entries.find(key);
			if (it == entries.end())
				return nullptr;

			if constexpr (Order == EvictionOrder::Lru)
				evictionQueue.splice(evictionQueue.end(), evictionQueue, it->second.position);

			return &it->second.value;
		}

		const V* Find(const K& key) const
		{
			const auto it = entries.find(key);
			return it != entries.end() ? &it->second.value : nullptr;
		}

		bool Contains(const K& key) const { return entries.contains(key); }

		std::size_t Size() const { return entries.size(); }

		void InsertOrAssign(const K& key, V value, std::size_t maxEntries)
		{
			InsertOrAssign(key, std::move(value), maxEntries, [](const V&) { return true; });
		}

		template <class CanEvict>
		void InsertOrAssign(const K& key, V value, std::size_t maxEntries, CanEvict&& canEvict)
		{
			if (const auto it = entries.find(key); it != entries.end()) {
				it->second.value = std::move(value);
				if constexpr (Order == EvictionOrder::Lru)
					evictionQueue.splice(evictionQueue.end(), evictionQueue, it->second.position);
			} else {
				evictionQueue.push_back(key);
				try {
					entries.emplace(key, Entry{ std::move(value), std::prev(evictionQueue.end()) });
				} catch (...) {
					evictionQueue.pop_back();
					throw;
				}
			}

			for (auto oldest = evictionQueue.begin(); entries.size() > maxEntries && oldest != evictionQueue.end();) {
				const auto entry = entries.find(*oldest);
				if (entry != entries.end() && !canEvict(entry->second.value)) {
					++oldest;
					continue;
				}

				if (entry != entries.end())
					entries.erase(entry);
				oldest = evictionQueue.erase(oldest);
			}
		}

		void Clear()
		{
			entries.clear();
			evictionQueue.clear();
		}

	private:
		struct Entry
		{
			V value;
			typename std::list<K>::iterator position;
		};

		std::unordered_map<K, Entry, Hash> entries;
		std::list<K> evictionQueue;
	};

	template <class T, std::size_t Capacity, EvictionOrder Order = EvictionOrder::Fifo>
	class TerrainCache
	{
	public:
		using Snapshot = std::shared_ptr<const T>;

		bool Contains(const WorldCellKey& key)
		{
			// Refresh the LRU entry on a hit
			std::scoped_lock lock(mutex);
			return tiles.Find(key) != nullptr;
		}

		void Publish(const WorldCellKey& key, Snapshot snapshot)
		{
			std::scoped_lock lock(mutex);
			tiles.InsertOrAssign(key, std::move(snapshot), Capacity);
		}

		std::array<Snapshot, 9> Neighborhood(const WorldCellKey& key)
		{
			std::array<Snapshot, 9> result{};
			std::scoped_lock lock(mutex);

			for (int dy = -1; dy <= 1; ++dy) {
				for (int dx = -1; dx <= 1; ++dx) {
					if (const auto* entry = tiles.Find({ key.world, key.x + dx, key.y + dy }))
						result[(dy + 1) * 3 + dx + 1] = *entry;
				}
			}

			return result;
		}

		void Clear()
		{
			std::scoped_lock lock(mutex);
			tiles.Clear();
		}

	private:
		std::mutex mutex;
		EvictingCache<WorldCellKey, Snapshot, Order, WorldCellKey::Hash> tiles;
	};

	namespace CaseInsensitiveString
	{
		inline constexpr unsigned char Fold(unsigned char c) noexcept
		{
			return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
		}

		struct Equal
		{
			bool operator()(std::string_view left, std::string_view right) const noexcept
			{
				if (left.size() != right.size()) {
					return false;
				}

				for (std::size_t i = 0; i < left.size(); ++i) {
					if (Fold(static_cast<unsigned char>(left[i])) != Fold(static_cast<unsigned char>(right[i]))) {
						return false;
					}
				}

				return true;
			}
		};

		struct Hash
		{
			std::size_t operator()(std::string_view value) const noexcept
			{
				std::size_t hash = 14695981039346656037ull;
				for (unsigned char c : value) {
					hash = (hash ^ Fold(c)) * 1099511628211ull;
				}

				return hash;
			}
		};
	}

	void ReportAndFailTimed(const std::string& a_message);

	inline std::filesystem::path GetProgressFilePath()
	{
		static const auto path = [] {
			const auto normal = Files::GamePath(L"PrecacheGrass.txt");
			const auto doubled = Files::GamePath(L"PrecacheGrass.txt.txt");
			std::error_code error;
			if (std::filesystem::is_regular_file(normal, error)) {
				return normal;
			}

			if ((!error || Files::IsMissing(error)) && std::filesystem::is_regular_file(doubled, error)) {
				return doubled;
			}

			if (error && !Files::IsMissing(error)) {
				logger::error("Failed to locate the progress file: {}", error.message());
			}

			return normal;
		}();
		return path;
	}

	class CachedFormList final
	{
	public:
		static std::unique_ptr<CachedFormList> TryParse(const std::string& input, const std::string& settingNameForLog);

		void PrintList(const std::string& settingNameForLog) const;

		bool Contains(RE::FormID formId) const { return Ids.contains(formId); }

		bool Empty() const { return Ids.empty(); }

		const std::unordered_set<RE::FormID>& GetAllFormIDs() const { return Ids; }

	private:
		std::unordered_set<RE::FormID> Ids;
	};

	namespace StringHelpers
	{
		inline std::vector<std::string> Split(std::string_view str, char delim, bool removeEmpty)
		{
			std::vector<std::string> tokens;
			for (auto part : str | std::views::split(delim)) {
				if (!removeEmpty || !part.empty())
					tokens.emplace_back(part.begin(), part.end());
			}

			return tokens;
		}

		inline std::vector<std::string> SplitAtAny(std::string_view str, std::string_view delims, bool removeEmpty)
		{
			std::vector<std::string> tokens;
			std::size_t start = 0;

			while (start <= str.size()) {
				const auto end = str.find_first_of(delims, start);
				const auto part = end == std::string_view::npos ? str.substr(start) : str.substr(start, end - start);

				if (!removeEmpty || !part.empty())
					tokens.emplace_back(part);

				if (end == std::string_view::npos)
					break;

				start = end + 1;
			}

			return tokens;
		}

		inline std::string ToLower(std::string_view value)
		{
			std::string result(value);
			std::ranges::transform(result, result.begin(), [](unsigned char c) { return static_cast<char>(CaseInsensitiveString::Fold(c)); });
			return result;
		}

		inline std::string NormalizePath(std::string_view value)
		{
			std::string result(value);
			std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(CaseInsensitiveString::Fold(c)); });
			return result;
		}

		inline std::string Trim(std::string_view s)
		{
			return std::string(TrimView(s));
		}
	}
}
