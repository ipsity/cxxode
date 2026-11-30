#include "app/interactive.hpp"

#include <algorithm>
#include <charconv>

namespace ode {

void interactive_ui::model_command(std::string_view arg) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto end = arg.find_last_not_of(whitespace);
    if (end == std::string_view::npos) {
        show_model_providers();
        return;
    }
    arg = arg.substr(0, end + 1);
    const auto separator = arg.find_first_of(whitespace);
    if (separator != std::string_view::npos) {
        const auto model = arg.find_first_not_of(whitespace, separator);
        if (model == std::string_view::npos || arg.find_first_of(whitespace, model) != std::string_view::npos) {
            note("用法 /model [服务商] <模型 ID>", ui::tone::error);
            return;
        }
        select_model(std::string(arg.substr(0, separator)), std::string(arg.substr(model)));
    } else if (arg.find_first_not_of("0123456789") == std::string_view::npos) {
        std::size_t number = 0;
        const auto parsed = std::from_chars(arg.data(), arg.data() + arg.size(), number);
        if (parsed.ec != std::errc{} || number == 0) {
            note("模型编号无效", ui::tone::error);
            return;
        }
        fetch_provider_models(app_.config.provider, number);
    } else {
        select_model(app_.config.provider, std::string(arg));
    }
}

void interactive_ui::show_model_providers() {
    selection_state menu;
    menu.title = "选择模型服务商";
    for (const auto& [name, entry] : app_.config.providers) {
        provider_config connection;
        if (resolve_provider(app_.config, name, connection)) continue;
        if (name == app_.config.provider) {
            menu.selected_index = menu.items.size();
            menu.details.push_back(app_.core->model.empty() ? "当前 · 未选择模型" : "当前 · " + app_.core->model);
        } else {
            menu.details.emplace_back();
        }
        menu.items.push_back(name);
    }
    if (menu.items.empty()) {
        note("没有可用的服务商，请先使用 /login 配置 API 密钥", ui::tone::error);
        return;
    }
    menu.on_select = [this, names = menu.items](std::size_t index) { fetch_provider_models(names[index]); };
    selection_ = std::move(menu);
}

void interactive_ui::fetch_provider_models(const std::string& name, std::optional<std::size_t> number) {
    provider_config connection;
    if (const auto error = resolve_provider(app_.config, name, connection)) {
        note(*error, ui::tone::error);
        return;
    }
    model_lookup_ = model_lookup{name, number, {}, !number};
    start_job([connection = std::move(connection), result = &model_lookup_->result](agent_events&, cancel_token& cancel) {
        *result = list_models(connection, &cancel);
        return cancel.cancelled() ? turn_result{stop_reason::cancelled, {}} : turn_result{};
    }, false, false);
}

void interactive_ui::finish_model_lookup() {
    if (!model_lookup_) return;
    auto [name, number, available, return_to_providers] = std::move(*model_lookup_);
    model_lookup_.reset();
    if (cancel_.cancelled()) {
        if (return_to_providers) show_model_providers();
        return;
    }

    const bool current = name == app_.config.provider;
    const auto configured = resolve_model_alias(configured_model(app_.config, name));
    const auto& preferred = current ? app_.core->model : configured;
    auto& models = available.models;
    if (!available.error.empty()) {
        note(name + " · " + available.error, ui::tone::error);
        provider_config connection;
        resolve_provider(app_.config, name, connection);
        for (const auto& id : {preferred, configured}) {
            if (id.empty() || std::ranges::find(models, id, &model_info::id) != models.end()) continue;
            models.push_back({id, id, "配置中的模型", known_model_context_window(connection, id)});
        }
    }
    if (number) {
        if (*number <= models.size()) {
            const auto& model = models[*number - 1];
            select_model(name, model.id, model.context_window);
        } else {
            note("模型编号无效，也可用 /model <模型 ID>", ui::tone::error);
        }
        return;
    }

    selection_state menu;
    menu.title = "选择模型 · " + name;
    if (!models.empty()) menu.search.emplace();
    for (const auto& model : models) {
        if (model.id == preferred) menu.selected_index = menu.items.size();
        menu.items.push_back(model.id);
        auto detail = model.description;
        if (detail.empty() && model.name != model.id) detail = model.name;
        if (model.context_window > 0) {
            if (!detail.empty()) detail += ' ';
            detail += "(" + short_count(model.context_window) + ")";
        }
        if (current && model.id == preferred) {
            if (!detail.empty()) detail += " · ";
            detail += "当前";
        }
        menu.details.push_back(std::move(detail));
    }
    menu.items.emplace_back("手动输入模型 ID");
    menu.on_select = [this, name = std::move(name), models = std::move(models)](std::size_t index) {
        if (index == models.size()) {
            editor_.set("/model " + name + " ");
            hint_ = "输入模型 ID 后按 Enter";
            hint_at_ = steady::now();
        } else {
            select_model(name, models[index].id, models[index].context_window);
        }
    };
    menu.on_cancel = [this] { show_model_providers(); };
    selection_ = std::move(menu);
}

void interactive_ui::select_model(const std::string& name, const std::string& model, std::size_t context_window) {
    if (const auto error = app_.select_model(name, model, context_window)) {
        note(*error, ui::tone::error);
        return;
    }
    if (!save_model_selection(name, app_.core->model, app_.config.user_settings_path)) {
        note("模型已切换，但无法保存到下次启动", ui::tone::error);
    }
    note("已切换到 " + name + " · " + app_.core->model, ui::tone::accent);
}

} // namespace ode
