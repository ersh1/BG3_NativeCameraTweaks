#include "Settings.h"

namespace
{
	class TomlEditor
	{
	public:
		explicit TomlEditor(std::string_view a_text) :
			text(a_text), newline(text.contains("\r\n") ? "\r\n" : "\n")
		{
			for (size_t i = 0; i < text.size(); ++i) {
				if (text[i] == '\n') lines.push_back(i + 1);
			}
		}

		bool Update(toml::table& a_parent, std::string_view a_name, const toml::table& a_values,
			const toml::table* a_previous = nullptr, std::string_view a_group = {})
		{
			auto* section = a_parent[a_name].as_table();
			std::string missing;
			for (const auto& [key, value] : a_values) {
				// Skip unchanged settings
				if (a_previous && (*a_previous)[key] == toml::node_view{ value }) continue;

				if (!section) {
					section = a_parent.insert(a_name, toml::table{}).first->second.as_table();
					if (!section) return false;
				}
				const auto* old = section->get(key);
				if (old) {
					if (toml::node_view{ *old } == toml::node_view{ value }) continue;
					if (old->is_integer() && value.is_floating_point() && old->value<double>() == value.value<double>()) continue;
				}

				const auto start = old ? Offset(old->source().begin) : 0;
				auto flags = toml::toml_formatter::default_flags;
				if (old && value.is_string() && text[start] == '"') {
					flags &= ~toml::format_flags::allow_literal_strings;
				}
				std::ostringstream formatted;
				formatted << toml::toml_formatter{ value, flags };
				if (old) {
					edits.push_back({ start, Offset(old->source().end), formatted.str() });
				} else {
					if (!section->is_inline()) missing += newline;
					else if (!section->empty()) missing += ", ";
					missing += std::string(key.str()) + " = " + formatted.str();
				}
				section->insert_or_assign(key, value);
			}

			if (missing.empty()) return true;
			if (section->is_inline()) {
				const auto pos = Offset(section->source().end) - 1;
				edits.push_back({ pos, pos, std::move(missing) });
			} else if (auto line = section->source().begin.line) {
				const auto end = text.find_first_of("\r\n", lines[line - 1]);
				const auto pos = std::min(end, text.size());
				edits.push_back({ pos, pos, std::move(missing) });
			} else {
				std::ostringstream header;
				if (a_group.empty()) header << a_name;
				else header << a_group << '.' << toml::value{ std::string(a_name) };
				if (!appended.empty()) appended += newline;
				appended += "[" + header.str() + "]" + missing + newline;
			}
			return true;
		}

		void DeleteProfile(toml::table& a_root, const Settings::ProfileEdit& a_profile)
		{
			auto* group = a_root[a_profile.group].as_table();
			if (!group) return;
			auto* profile = (*group)[a_profile.name].as_table();
			if (!profile) return;

			// Remove only this header and its assignments, leaving standalone comments alone.
			const auto header = profile->source().begin.line;
			RemoveLines(header, header);
			for (const auto& [key, value] : *profile) {
				RemoveLines(key.source().begin.line, value.source().end.line);
			}
			group->erase(a_profile.name);
			if (group->empty() && group->source().begin.line == header) a_root.erase(a_profile.group);
		}

		std::optional<std::string> Finish(const toml::table& a_expected)
		{
			std::ranges::sort(edits, {}, &Edit::begin);
			std::string output;
			size_t pos = 0;
			for (const auto& edit : edits) {
				if (edit.begin < pos || edit.end > text.size()) return std::nullopt;
				output += text.substr(pos, edit.begin - pos);
				output += edit.replacement;
				pos = edit.end;
			}
			output += text.substr(pos);
			if (!appended.empty()) {
				if (!output.empty() && output.back() != '\n') output += newline;
				if (!output.empty() && !output.ends_with(newline + newline)) output += newline;
				output += appended;
			}

			auto check = toml::parse(output);
			if (!check || check.table() != a_expected) return std::nullopt;
			return output;
		}

	private:
		size_t Offset(toml::source_position a_pos) const
		{
			size_t offset = lines[a_pos.line - 1];
			for (size_t col = 1; col < a_pos.column && offset < text.size(); ++col) {
				do {
					++offset;
				} while (offset < text.size() && (text[offset] & 0xC0) == 0x80);
			}
			return offset;
		}

		void RemoveLines(size_t a_first, size_t a_last)
		{
			edits.push_back({ lines[a_first - 1], a_last < lines.size() ? lines[a_last] : text.size(), {} });
		}

		struct Edit
		{
			size_t begin, end;
			std::string replacement;
		};

		std::string_view text;
		std::string newline;
		std::vector<size_t> lines{ 0 };
		std::vector<Edit> edits;
		std::string appended;
	};
}

namespace Settings
{
	std::optional<std::string> Main::Save(const std::optional<ProfileEdit>& a_profile)
	{
		WriteLocker locker(Lock);
		const std::filesystem::path path(CONFIG_PATH);
		std::string original;
		std::error_code ec;
		if (std::filesystem::exists(path, ec)) {
			std::ifstream input(path, std::ios::binary | std::ios::ate);
			const auto size = input.tellg();
			if (size < 0) return "could not open the existing configuration.";
			original.resize(static_cast<size_t>(size));
			if (!input.seekg(0).read(original.data(), size)) return "could not read the existing configuration.";
		} else if (ec) {
			return ec.message();
		}

		constexpr std::string_view bom = "\xEF\xBB\xBF";
		std::string_view text = original;
		if (text.starts_with(bom)) text.remove_prefix(bom.size());
		auto parsed = toml::parse(text);
		if (!parsed) {
			return std::format("invalid TOML at line {}.", parsed.error().source().begin.line);
		}

		auto& document = parsed.table();
		TomlEditor editor(text);
		auto current = Snapshot();
		for (const auto& [section, values] : current) {
			auto* previous = text.empty() ? nullptr : savedSettings[section].as_table();
			if (!editor.Update(document, section.str(), *values.as_table(), previous)) {
				return std::format("'{}' is not a table.", section.str());
			}
		}
		if (a_profile) {
			if (a_profile->values) {
				auto* group = document.insert(a_profile->group, toml::table{}).first->second.as_table();
				if (!group || !editor.Update(*group, a_profile->name, *a_profile->values, nullptr, a_profile->group)) {
					return "profile name conflicts with an existing value.";
				}
			} else {
				editor.DeleteProfile(document, *a_profile);
			}
		}

		auto updated = editor.Finish(document);
		if (!updated) return "could not safely edit the TOML.";
		if (*updated != text) {
			auto temp = path;
			temp += ".tmp";
			std::ofstream output(temp, std::ios::binary | std::ios::trunc);
			if (!output) return "could not write to the NativeMods folder.";
			if (original.starts_with(bom)) output << bom;
			output << *updated;
			output.close();
			if (output) std::filesystem::rename(temp, path, ec);
			if (!output || ec) {
				std::error_code ignored;
				std::filesystem::remove(temp, ignored);
				return ec ? ec.message() : "could not write the configuration file.";
			}
		}
		savedSettings = std::move(current);
		return std::nullopt;
	}
}
