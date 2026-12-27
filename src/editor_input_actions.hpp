#pragma once

#include "editor_panels.hpp"
#include "input_actions.hpp"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace nane {

// Editing is confined to the active project. The caller owns persistence
// alongside the existing action table and gamepad settings.
class ProjectActionEditor {
    std::array<char,128> name_{};
    std::array<char,193> label_{};
    std::string selected_;
    InputKey extra_ = InputKey::none;

    using Menu = std::optional<std::vector<std::string>>;

    static Menu menu_copy(const InputActionSystem& input) {
        if (const auto* list = input.controls_menu()) return *list;
        return std::nullopt;
    }

    static std::vector<ProjectInputAction> copy(const InputActionSystem& input) {
        auto actions = input.project_actions();
        return {actions.begin(),actions.end()};
    }

    template<class T> static bool choose(const char* title,T& current,int count) {
        bool changed = false;
        if (ImGui::BeginCombo(title,to_token(current).data())) {
            for (int i=0;i<count;++i) {
                const auto item = static_cast<T>(i);
                if (ImGui::Selectable(to_token(item).data(),item==current)) {
                    current = item;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        return changed;
    }

    void select(const ProjectInputAction* action) {
        selected_ = action ? action->id : "";
        label_.fill(0);
        if (action) std::memcpy(label_.data(),action->label.data(),std::min(action->label.size(),label_.size()-1));
        extra_ = InputKey::none;
    }

    void edit_menu(InputActionSystem& input, std::string& error) {
        bool custom = input.controls_menu()!=nullptr;
        if (ImGui::Checkbox("Project controls menu",&custom)) {
            Menu next;
            if (custom) {
                next.emplace();
                for (const auto& a : input.project_actions()) next->push_back(a.id);
            }
            (void)input.configure_actions(copy(input),std::move(next),error);
        }
        const auto* menu = input.controls_menu();
        if (!menu) return;
        ImGui::TextWrapped("Players can rebind these actions in Settings. Other bindings still work.");
        std::string add;
        if (ImGui::BeginCombo("Add to menu","Choose action")) {
            auto offer = [&](std::string_view id) {
                if (std::ranges::find(*menu,id)==menu->end() && ImGui::Selectable(id.data())) add=id;
            };
            for (std::size_t i=0;i<input_action_count;++i) offer(to_token(static_cast<InputAction>(i)));
            for (const auto& a : input.project_actions()) offer(a.id);
            ImGui::EndCombo();
        }
        if (!add.empty()) {
            auto next = *menu;
            next.push_back(std::move(add));
            (void)input.configure_actions(copy(input),std::move(next),error);
            return;
        }
        for (std::size_t i=0;i<menu->size();++i) {
            ImGui::PushID(static_cast<int>(i));
            const bool remove = ImGui::SmallButton("Remove");
            ImGui::SameLine();
            ImGui::BeginDisabled(i==0);
            const bool up = ImGui::SmallButton("Up");
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i+1==menu->size());
            const bool down = ImGui::SmallButton("Down");
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextUnformatted((*menu)[i].c_str());
            ImGui::PopID();
            if (remove || up || down) {
                auto next = *menu;
                if (remove) next.erase(next.begin()+static_cast<std::ptrdiff_t>(i));
                else std::swap(next[i],next[up ? i-1 : i+1]);
                (void)input.configure_actions(copy(input),std::move(next),error);
                return;
            }
        }
    }

public:
    void draw(InputActionSystem& input, std::string& error) {
        if (!editor_panels::tree("Project actions")) return;
        ImGui::TextWrapped("Changes apply to this session. Use Save Bindings to keep them.");
        ImGui::InputText("New action ID",name_.data(),name_.size());
        if (ImGui::Button("Add project action")) {
            auto actions = copy(input);
            actions.push_back({.id=name_.data()});
            if (input.configure_actions(std::move(actions),menu_copy(input),error)) {
                select(input.project_action(name_.data()));
                name_.fill(0);
            }
        }
        if (!input.project_action(selected_) && !input.project_actions().empty()) select(&input.project_actions().front());
        if (ImGui::BeginCombo("Action ID",selected_.c_str())) {
            for (const auto& item : input.project_actions()) {
                if (ImGui::Selectable(item.id.c_str(),item.id==selected_)) select(&item);
            }
            ImGui::EndCombo();
        }
        if (const auto* source = input.project_action(selected_)) {
            ImGui::PushID(source->id.c_str());
            ImGui::InputText("Label or @key",label_.data(),label_.size());
            bool changed = ImGui::IsItemDeactivatedAfterEdit();
            auto binding = source->binding;
            auto context = source->context;
            changed |= choose("Context",context,4);
            changed |= choose("Primary",binding.primary_key,static_cast<int>(input_key_count));
            changed |= choose("Secondary",binding.secondary_key,static_cast<int>(input_key_count));
            changed |= choose("Gamepad",binding.gamepad_button,static_cast<int>(gamepad_button_count));
            constexpr std::array directions{"none","up","down","left","right"};
            int wheel = static_cast<int>(source->wheel);
            changed |= ImGui::Combo("Wheel",&wheel,directions.data(),static_cast<int>(directions.size()));
            choose("Additional key",extra_,static_cast<int>(input_key_count));
            const bool append = ImGui::SmallButton("Add key") && extra_!=InputKey::none;
            InputKey discard = InputKey::none;
            for (const auto key : source->extra_keys) {
                ImGui::PushID(static_cast<int>(key));
                if (ImGui::SmallButton("Remove key")) discard=key;
                ImGui::SameLine();
                ImGui::TextUnformatted(to_token(key).data());
                ImGui::PopID();
            }
            const bool remove = ImGui::Button("Remove project action");
            ImGui::PopID();
            if (changed || append || discard!=InputKey::none || remove) {
                auto items = copy(input);
                auto menu = menu_copy(input);
                auto it = std::ranges::find(items,selected_,&ProjectInputAction::id);
                if (remove) {
                    items.erase(it);
                    if (menu) std::erase(*menu,selected_);
                } else {
                    it->label = label_.data();
                    it->binding = binding;
                    it->context = context;
                    it->wheel = static_cast<WheelDirection>(wheel);
                    if (append) it->extra_keys.push_back(extra_);
                    if (discard!=InputKey::none) std::erase(it->extra_keys,discard);
                }
                if (input.configure_actions(std::move(items),std::move(menu),error) && remove) select(nullptr);
            }
        }
        if (editor_panels::tree("Settings menu")) {
            edit_menu(input,error);
            ImGui::TreePop();
        }
        ImGui::TreePop();
    }
};

} // namespace nane
