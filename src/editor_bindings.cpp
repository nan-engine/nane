#include "editor_bindings.hpp"
#include "gameplay_defaults.hpp"
#include "editor_components.hpp"
#include "editor_panels.hpp"
#include "asset_browser.hpp"
#include "audio_engine.hpp"
#include "renderer.hpp"

#include <imgui.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstring>
#include <ranges>

namespace nane {
namespace {
using Json = nlohmann::json;
const char* string_of(const Json& item, std::string_view key, const char* fallback) {
    const auto it = item.find(key);
    return it == item.end() ? fallback : it->get_ref<const std::string&>().c_str();
}

NanePropertyV1 property(const std::string& id, const Json& item, std::vector<const char*>& choices) {
    const auto& type = item.at("type");
    const auto kind = type == "bool" ? NANE_PROPERTY_BOOL : type == "int" ? NANE_PROPERTY_INT :
        type == "float" ? NANE_PROPERTY_FLOAT : type == "color" ? NANE_PROPERTY_COLOR :
        type == "choice" ? NANE_PROPERTY_CHOICE : type == "entity" ? NANE_PROPERTY_ENTITY : NANE_PROPERTY_TEXT;
    if (kind == NANE_PROPERTY_CHOICE) {
        for (const auto& choice : item.at("choices"))
            choices.push_back(choice.get_ref<const std::string&>().c_str());
        choices.push_back(nullptr);
    }
    return {id.c_str(), string_of(item, "label", id.c_str()), kind, item.value("min", 0.F),
        item.value("max", 0.F), item.value("step", 0.F), choices.data(), nullptr, string_of(item,"help",nullptr)};
}

std::string token(SceneNodeKind kind) {
    std::string result(to_string(kind));
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        else if (c == ' ') c = '_';
    }
    return result;
}

constexpr std::array channels{"base_color", "normal", "metallic_roughness", "emissive",
                                 "displacement", "landscape_detail", "detail"};
constexpr std::array kinds{"animation", "material", "texture", "audio", "model", "prefab",
                             "file", "text", "float", "int", "bool", "color", "choice", "shader"};

bool asset_kind(const Json& kind) {
    return kind == "audio" || kind == "model" || kind == "animation" ||
           kind == "material" || kind == "texture" || kind == "prefab" || kind == "file";
}
Json new_value(std::string_view type, const AssetEntry* selection) {
    if (type == "entity") return Json{{"$entity",""}};
    if (type == "bool") return false;
    if (type == "color") return Json::array({1.F,1.F,1.F});
    if (type == "int" || type == "float" || type == "choice") return 0;
    if (selection && ProjectBindings::accepts_asset(type,selection->relative_display))
        return selection->relative_display;
    return "";
}

bool edit_value(const Json& entry, Json& v, const std::string& id) {
    std::vector<const char*> options;
    const auto f = property(id,entry,options);
    ImGui::SetNextItemWidth(-1);
    if (entry.at("type")=="shader") {
        int number=v.get<int>();
        const bool edited=ImGui::InputInt("##ProgramNumber",&number);
        if (edited) v=std::clamp(number,1,65535);
        ImGui::TextWrapped("Source: shaders/materials/%d.glsl",v.get<int>());
        ImGui::TextWrapped("Keep this number stable. Build project materials after changing the program list or GLSL.");
        return edited;
    }
    switch (f.kind) {
    case NANE_PROPERTY_FLOAT: {
        float x = v.get<float>();
        if (!ImGui::DragFloat("##value",&x,f.step > 0 ? f.step : .01F,f.minimum,f.maximum,
                              "%.4g",ImGuiSliderFlags_AlwaysClamp)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_INT: {
        int x = v.get<int>();
        if (!ImGui::DragInt("##value",&x,f.step > 0 ? f.step : 1.F,int(f.minimum),int(f.maximum),
                            "%d",ImGuiSliderFlags_AlwaysClamp)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_CHOICE: {
        int x = v.get<int>();
        if (!ImGui::Combo("##value",&x,f.choices,int(options.size()-1))) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_COLOR: {
        auto rgb = v.get<std::array<float,3>>();
        if (!ImGui::ColorEdit3("##value",rgb.data())) return false;
        v = {rgb[0],rgb[1],rgb[2]};
        return true;
    }
    case NANE_PROPERTY_BOOL: {
        bool x = v.get<bool>();
        if (!ImGui::Checkbox("##value",&x)) return false;
        v = x;
        return true;
    }
    default: {
        std::array<char,4097> text{};
        const auto& original = v.get_ref<const std::string&>();
        std::memcpy(text.data(),original.data(),std::min(text.size()-1,original.size()));
        bool edited = ImGui::InputText("##value",text.data(),text.size());
        if (edited) v = text.data();
        if (asset_kind(entry.at("type")) && ImGui::BeginDragDropTarget()) {
            if (const auto* payload = ImGui::AcceptDragDropPayload("NANE_ASSET_PATH");
                payload && payload->Data && payload->DataSize>1 && payload->DataSize<=int(text.size())) {
                const std::string_view path(static_cast<const char*>(payload->Data),
                                            static_cast<std::size_t>(payload->DataSize));
                if (path.find('\0')==path.size()-1 &&
                    ProjectBindings::accepts_asset(string_of(entry,"type",""),path.substr(0,path.size()-1))) {
                    v = path.substr(0,path.size()-1);
                    edited = true;
                }
            }
            ImGui::EndDragDropTarget();
        }
        return edited;
    }
    }
}
bool edit_descriptor(Json& item) {
    if (!editor_panels::tree("Properties",ImGuiTreeNodeFlags_SpanAvailWidth)) return false;
    bool changed = false;
    const auto label = [&](const char* name, std::size_t size, std::string_view key) {
        auto value = item.value(key,std::string{});
        value.resize(size,'\0');
        if (ImGui::InputText(name,value.data(),value.size())) {
            if (value[0]) item[key] = value.c_str();
            else item.erase(key);
            changed = true;
        }
    };
    label("Label",256,"label");
    label("Help",2049,"help");
    const auto& type = item.at("type");
    if (type == "choice") {
        auto& options = item.at("choices");
        for (std::size_t i=0; i<options.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            auto value = options.at(i).get<std::string>();
            value.resize(256,'\0');
            if (ImGui::InputText("Option",value.data(),value.size())) {
                options.at(i) = value.c_str();
                changed = true;
            }
            ImGui::PopID();
        }
        if (options.size()<1024 && ImGui::SmallButton("Append option")) {
            options.push_back("Option " + std::to_string(options.size()+1));
            changed = true;
        }
        if (options.size()>1 && ImGui::SmallButton("Remove last option")) {
            options.erase(options.size()-1);
            if (item.at("value") >= options.size()) item.at("value") = 0;
            changed = true;
        }
    }
    if (type == "int" || type == "float") {
        const bool integer = type=="int";
        bool bounded = item.contains("min");
        if (ImGui::Checkbox("Limit range",&bounded)) {
            if (bounded) {
                if (integer) {
                    const int v = item.at("value").get<int>();
                    item["min"] = std::min(0,v);
                    item["max"] = std::max(1,v);
                } else {
                    const float v = item.at("value").get<float>();
                    item["min"] = std::min(0.F,v);
                    item["max"] = std::max(1.F,v);
                }
            } else {
                item.erase("min");
                item.erase("max");
            }
            changed = true;
        }
        const auto number = [&](const char* key, int initial, float initial_float) {
            if (integer) {
                auto current = item.value(key,initial);
                if (ImGui::InputInt(key,&current)) { item[key] = std::clamp(current,-16777216,16777216); changed = true; }
            } else {
                auto current = item.value(key,initial_float);
                if (ImGui::InputFloat(key,&current,0,0,"%.6g") && std::isfinite(current)) {
                    item[key] = current;
                    changed = true;
                }
            }
        };
        if (bounded) { number("min",0,0.F); number("max",1,1.F); }
        number("step",1,.01F);
    }
    ImGui::TreePop();
    return changed;
}

bool edit_events(Json& entry, const Json& project) {
    if (!editor_panels::tree("Events",ImGuiTreeNodeFlags_SpanAvailWidth)) return false;
    bool dirty = false;
    if (!entry.contains("events")) {
        ImGui::TextWrapped("Using events embedded in the clip.");
        if (ImGui::SmallButton("Define replacement events")) {
            entry["events"] = Json::array();
            dirty = true;
        }
    } else if (ImGui::SmallButton("Restore embedded events")) {
        entry.erase("events");
        dirty = true;
    }
    if (entry.contains("events")) {
        auto& list = entry.at("events");
        int remove = -1;
        for (std::size_t i=0;i<list.size();++i) {
            auto& event = list[i];
            ImGui::PushID(int(i));
            ImGui::Separator();
            auto phase = event.at("phase").get<float>() * 100.F;
            if (ImGui::SliderFloat("Phase",&phase,0,100,"%.2f%%",ImGuiSliderFlags_AlwaysClamp)) {
                event["phase"]=std::clamp(phase*.01F,0.F,1.F);
                dirty = true;
            }
            const auto input = [&](const char* label, std::size_t capacity, std::string_view key) {
                std::array<char,4097> text{};
                const auto it = event.find(key);
                if (it!=event.end()) {
                    const auto& s = it->get_ref<const std::string&>();
                    std::memcpy(text.data(),s.data(),std::min(capacity-1,s.size()));
                }
                if (ImGui::InputText(label,text.data(),capacity)) {
                    event[key]=text.data();
                    dirty = true;
                }
            };
            input("Name",256,"name");
            if (ImGui::BeginCombo("Kind",string_of(event,"kind","generic"))) {
                for (auto kind : {AnimationEventKind::generic,AnimationEventKind::sound_cue,
                        AnimationEventKind::hitbox_begin,AnimationEventKind::hitbox_end}) {
                    const std::string name(to_token(kind));
                    if (ImGui::Selectable(name.c_str(),event.at("kind").get_ref<const std::string&>()==name)) {
                        event["kind"]=name;
                        dirty=true;
                    }
                }
                ImGui::EndCombo();
            }
            input("Payload",4097,"payload");
            if (event.at("kind")=="sound_cue" && project.contains("slots") &&
                ImGui::BeginCombo("Audio slot","Choose...")) {
                for (const auto& [id,slot] : project.at("slots").items()) {
                    if (slot.at("type")=="audio" && ImGui::Selectable(id.c_str())) {
                        event["payload"]="@"+id;
                        dirty=true;
                    }
                }
                ImGui::EndCombo();
            }
            float value = event.value("value",1.F);
            if (ImGui::DragFloat("Value",&value,.01F)) {event["value"]=value; dirty=true;}
            if (ImGui::SmallButton("Remove event")) remove=int(i);
            ImGui::PopID();
        }
        if (remove>=0) {list.erase(std::size_t(remove));dirty=true;}
        if (ImGui::SmallButton("Add event")) {
            list.push_back({{"kind","generic"},{"name","Event"},{"phase",.5F}});
            dirty=true;
        }
    }
    ImGui::TreePop();
    return dirty;
}
} // namespace

BindingEditor::Schema::Schema(const Json& descriptor) : spec(descriptor) {
    Json values = Json::object();
    for (const auto& [key, item] : spec.at("fields").items()) {
        fields.push_back(property(key,item,choices.emplace_back()));
        values[key] = item.at("value");
    }
    fields.emplace_back();
    defaults = values.dump();
    table = {string_of(spec,"label",""), fields.data(), this,
        [](void* ctx, const char* key, uint32_t kind, const char* asset) -> int {
            if (key) return 1;
            const auto& schema = static_cast<const Schema*>(ctx)->spec;
            const auto accepts = [&](const char* list, const auto& value) {
                const auto it = schema.find(list);
                return it == schema.end() || std::ranges::find(*it, Json(value)) != it->end();
            };
            return accepts("kinds",token(static_cast<SceneNodeKind>(kind))) && accepts("assets",asset);
        },
        [](void* ctx, uint32_t, uint32_t, const char*, uint32_t) {
            return static_cast<const Schema*>(ctx)->defaults.c_str();
        }};
}

void BindingEditor::open(const std::filesystem::path& root) {
    root_ = root;
    model_ = {};
    model_open_ = focus_model_ = false;
    project_.kind = 3;
    load(project_,{});
}

void BindingEditor::register_schemas() {
    schemas_.clear();
    const auto& doc = project_.saved.document();
    if (doc.contains("components"))
        for (const auto& [key, descriptor] : doc.at("components").items())
            schemas_.try_emplace(key, descriptor);
}

bool BindingEditor::load(Page& page, std::string_view model) {
    ProjectBindings candidate;
    if (!candidate.load(root_, model, page.status)) return false;
    auto metadata = candidate.model_slots();
    if (!model.empty() && !metadata.available) {
        page.status = "Missing or invalid model metadata.";
        return false;
    }
    if (page.target != model) {
        page.index = 0;
        page.kind = metadata.skinned ? 0 : 1;
        page.filter.fill(0);
        page.name.fill(0);
        page.target = model;
    }
    page.saved = std::move(candidate);
    page.metadata = std::move(metadata);
    page.draft = page.saved.document();
    page.first = 0;
    page.ready = true;
    page.dirty = false;
    if (model.empty()) register_schemas();
    return true;
}

bool BindingEditor::open_model(std::string_view model, std::string& error, bool focus) {
    if (model.empty()) {
        error = "Choose a model asset.";
        return false;
    }
    if (model_.target != model) {
        if (model_.dirty) {
            // Bring the draft back into view even if its window was closed.
            model_open_ = focus_model_ = true;
            error = "Save or discard pending model changes before opening another model.";
            return false;
        }
        if (!load(model_,model)) {
            error = model_.status;
            return false;
        }
    }
    model_open_ = true;
    focus_model_ = focus;
    error.clear();
    return true;
}

bool BindingEditor::model_window(Renderer& renderer, AudioEngine* audio,
                                 const AssetEntry* selection, bool editable) {
    if (!model_open_) return false;
    if (focus_model_) {
        ImGui::SetNextWindowFocus();
        focus_model_ = false;
    }
    const auto area = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowSize({std::min(460.F,area.x*.8F),std::min(540.F,area.y*.62F)},ImGuiCond_FirstUseEver);
    bool changed = false;
    const auto flags = model_.dirty ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None;
    if (editor_panels::begin("Model slots",&model_open_,flags)) {
        ImGui::BeginDisabled(!editable);
        changed = draw(renderer, audio, selection, model_.target);
        ImGui::EndDisabled();
    }
    ImGui::End();
    return changed;
}

bool BindingEditor::access(std::string_view model, const Json& request, bool reload,
                           Json& result, std::string& error) {
    const bool write = request.contains("value");
    auto& page = model.empty() ? project_ : model_;
    const bool visible = model.empty() || (page.ready && page.target == model);
    if (visible && (write || reload) && page.dirty) {
        error = "Save or discard pending Inspector edits first.";
        return false;
    }
    ProjectBindings catalog;
    if (!catalog.load(root_,model,error)) return false;
    const auto section = request.value("section",std::string("slots"));
    const auto name = request.value("name",std::string{});
    const auto& doc = catalog.document();
    const auto entries = doc.find(section);
    result = {{"model",model},{"section",section},{"changed",false},{"pending_edits",visible && page.dirty}};
    if (!reload && name.empty()) {
        if (!model.empty()) {
            const auto metadata = catalog.model_slots();
            if (!metadata.available) { error = "Missing or invalid model metadata."; return false; }
            result["materials"] = metadata.materials;
            result["clips"] = metadata.clips;
            result["skinned"] = metadata.skinned;
            auto& roles = result["animation_sets"] = Json::object();
            const auto& project = project_.saved.document();
            if (project.contains("animation_sets")) {
                for (const auto& [id, group] : project.at("animation_sets").items()) {
                    const auto& assets = group.at("assets");
                    if (std::ranges::find(assets,Json(model)) != assets.end()) roles[id] = group.at("clips");
                }
            }
        }
        auto& names = result["names"] = Json::array();
        if (entries != doc.end()) for (const auto& item : entries->items()) names.push_back(item.key());
        return true;
    }
    if (!reload) {
        const Json current = entries != doc.end() && entries->contains(name) ? entries->at(name) : Json(nullptr);
        if (request.contains("expected") && request.at("expected") != current) {
            error = "Entry changed. Read the current value before editing again.";
            return false;
        }
        result["name"] = name;
        result["value"] = current;
        if (!write || request.at("value") == current) return true;
        auto candidate = doc;
        const auto& value = request.at("value");
        if (value.is_null()) candidate.at(section).erase(name);
        else candidate[section][name] = value;
        if (!catalog.save(candidate,error)) return false;
        result["value"] = value;
        result["changed"] = true;
    }
    if (visible) {
        page.saved = std::move(catalog);
        page.metadata = page.saved.model_slots();
        page.draft = page.saved.document();
        page.status.clear();
        page.first = 0;
        page.ready = true;
        if (model.empty()) register_schemas();
    }
    return true;
}

bool BindingEditor::validate_component(const SceneNode& node, std::string_view key,
                                       const Json& fields, std::string& error) const {
    if (!project_.ready) { error = "Load the project bindings before editing."; return false; }
    const auto it = schemas_.find(std::string(key));
    if (it != schemas_.end() && !editor_components::accepts(it->second.table,nullptr,node)) {
        error = "This component does not accept the selected node.";
        return false;
    }
    return project_.saved.validate_instance(key,fields,error);
}

void BindingEditor::register_types(const SceneNode& node,
    std::map<std::string,const NaneEditorComponentV1*,std::less<>>& types) const {
    for (const auto& [id, schema] : schemas_)
        if (node.component(id) || editor_components::accepts(schema.table,nullptr,node))
            types.try_emplace(id,&schema.table);
}

void BindingEditor::edit_schemas(const AssetEntry* selection) {
    if (!editor_panels::tree("Component types and defaults",ImGuiTreeNodeFlags_SpanAvailWidth)) return;
    auto& doc = project_.draft;
    auto& dirty = project_.dirty;
    ImGui::TextWrapped("Shared defaults. On an object use Add Component and edit only its overrides.");
    ImGui::InputText("Type ID",component_name_.data(),component_name_.size());
    const bool exists = doc.contains("components") && doc.at("components").contains(component_name_.data());
    ImGui::BeginDisabled(!*component_name_.data() || exists);
    if (ImGui::Button("New component type")) {
        doc["components"][component_name_.data()] = {{"label",component_name_.data()},{"fields",Json::object()}};
        component_name_.fill(0);
        dirty = true;
    }
    ImGui::EndDisabled();
    std::string removed;
    if (doc.contains("components")) for (auto& [id, spec] : doc.at("components").items()) {
        ImGui::PushID(id.c_str());
        if (editor_panels::tree("##Type",ImGuiTreeNodeFlags_SpanAvailWidth,"%s",id.c_str())) {
            auto& fields = spec.at("fields");
            auto label = spec.at("label").get<std::string>();
            label.resize(256,'\0');
            if (ImGui::InputText("Display name",label.data(),label.size())) {
                spec["label"] = label.c_str();
                dirty = true;
            }
            if (spec.contains("assets"))
                for (const auto& asset : spec.at("assets"))
                    ImGui::TextWrapped("%s",asset.get_ref<const std::string&>().c_str());
            if (fields.empty()) ImGui::TextWrapped("Add a field before saving.");
            ImGui::InputText("Field ID",field_name_.data(),field_name_.size());
            static constexpr std::array options{"animation","material","texture","audio","model","prefab",
                                                    "file","text","float","int","bool","color","entity","choice"};
            ImGui::Combo("Field type",&field_kind_,options.data(),int(options.size()));
            ImGui::BeginDisabled(!*field_name_.data() || fields.contains(field_name_.data()));
            if (ImGui::SmallButton("Add field")) {
                const auto type = options.at(static_cast<std::size_t>(field_kind_));
                auto& field = fields[field_name_.data()];
                field = {{"type",type},{"value",new_value(type,selection)}};
                if (field.at("type")=="choice") field["choices"] = {"Option 1","Option 2"};
                field_name_.fill(0);
                dirty = true;
            }
            ImGui::EndDisabled();
            std::string erase;
            for (auto& [key, field] : fields.items()) {
                ImGui::PushID(key.c_str());
                ImGui::Separator();
                ImGui::TextWrapped("%s",string_of(field,"label",key.c_str()));
                if (field.contains("help")) ImGui::TextWrapped("%s",string_of(field,"help",""));
                if (field.at("type") != "entity") {
                    dirty |= edit_value(field,field.at("value"),key);
                    if (selection && ProjectBindings::accepts_asset(string_of(field,"type",""),selection->relative_display)) {
                        if (ImGui::SmallButton("Use selected")) { field["value"] = selection->relative_display; dirty = true; }
                        ImGui::SameLine();
                    }
                } else ImGui::TextDisabled("Each instance selects an entity.");
                dirty |= edit_descriptor(field);
                if (ImGui::SmallButton("Remove field")) erase = key;
                ImGui::PopID();
            }
            if (!erase.empty()) { fields.erase(erase); dirty = true; }
            if (ImGui::SmallButton("Remove type from editor")) removed = id;
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!removed.empty()) { doc.at("components").erase(removed); dirty = true; }
    ImGui::TreePop();
}

bool BindingEditor::draw_contacts(Json& entries, const AssetEntry* selection) {
    if (!editor_panels::section("Contact properties")) return false;
    ImGui::PushID("contact");
    bool changed = false;
    ImGui::TextWrapped("The project can read these values from a collision hit on this material.");
    static constexpr std::array kinds_contact{"text","audio","float","int","bool","color"};
    ImGui::InputText("Property",contact_name_.data(),contact_name_.size());
    ImGui::Combo("Type",&contact_kind_,kinds_contact.data(),int(kinds_contact.size()));
    ImGui::BeginDisabled(!contact_name_[0] || entries.contains(contact_name_.data()) || entries.size() >= 128);
    if (ImGui::SmallButton("Add property")) {
        const auto type = kinds_contact.at(static_cast<std::size_t>(contact_kind_));
        entries[contact_name_.data()] = {{"type",type},{"value",new_value(type,selection)}};
        contact_name_.fill(0);
        changed = true;
    }
    ImGui::EndDisabled();
    std::string remove;
    for (auto& [key,entry] : entries.items()) {
        ImGui::PushID(key.c_str());
        ImGui::TextWrapped("%s (%s)",key.c_str(),string_of(entry,"type",""));
        auto& value = entry.at("value");
        changed |= edit_value(entry,value,key);
        if (entry.at("type")=="audio") {
            if (selection && ProjectBindings::accepts_asset("audio",selection->relative_display) &&
                ImGui::SmallButton("Use selected")) {
                value = selection->relative_display;
                changed = true;
            }
            if (project_.ready && ImGui::BeginCombo("Audio slot",value.get_ref<const std::string&>().c_str())) {
                for (const auto& [id,item] : project_.saved.document().at("slots").items()) {
                    if (item.at("type")=="audio" && ImGui::Selectable(id.c_str())) {
                        value = "@" + id;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
        }
        if (ImGui::SmallButton("Remove")) remove = key;
        ImGui::PopID();
    }
    if (!remove.empty()) { entries.erase(remove); changed = true; }
    ImGui::PopID();
    return changed;
}

bool BindingEditor::choose_shader(std::string& selected, float& parameter) const {
    if (!project_.ready) return false;
    bool changed=false;
    if (ImGui::BeginCombo("Project shader",selected.empty() ? "Standard" : selected.c_str())) {
        if (ImGui::Selectable("Standard",selected.empty())) {
            selected.clear();
            parameter=1.F;
            changed=true;
        }
        bool found=false;
        for (const auto& [id,entry] : project_.saved.document().at("slots").items()) {
            if (entry.at("type")!="shader") continue;
            found=true;
            ImGui::PushID(id.c_str());
            if (ImGui::Selectable(id.c_str(),id==selected)) {
                selected=id;
                changed=true;
            }
            ImGui::PopID();
        }
        if (!found) ImGui::TextDisabled("Add shader slots under Inspector > Bindings");
        ImGui::EndCombo();
    }
    if (!selected.empty()) {
        if (const auto* binding=project_.saved.slot(selected,"shader"))
            ImGui::TextDisabled("shaders/materials/%d.glsl",binding->get<int>());
        else ImGui::TextWrapped("Unknown shader. Choose a program or restore the missing slot.");
        changed |= ImGui::DragFloat("Shader parameter",&parameter,.01F,-1.e6F,1.e6F,"%.4g",
                                    ImGuiSliderFlags_AlwaysClamp);
    }
    return changed;
}

bool BindingEditor::choose_audio(AudioSourceComponent& source) const {
    const auto current = source.path_view();
    if (!ImGui::BeginCombo("##Slot", current.starts_with('@') ? &source.asset_path.at(1) : "Choose..."))
        return false;
    bool changed = false;
    if (project_.ready) {
        for (const auto& [id,item] : project_.saved.document().at("slots").items()) {
            if (item.at("type") != "audio") continue;
            const bool selected = current.starts_with('@') && current.substr(1) == id;
            if (ImGui::Selectable(id.c_str(), selected)) { changed = source.set_path("@" + id); break; }
            if (selected) ImGui::SetItemDefaultFocus();
        }
    }
    ImGui::EndCombo();
    return changed;
}

bool BindingEditor::draw(Renderer& renderer, AudioEngine* audio, const AssetEntry* selection,
                         std::string_view model, SceneUuid selected_node) {
    const bool local = !model.empty();
    auto& page = local ? model_ : project_;
    const bool other = local && page.target != model;
    const bool picked = selection && selection->kind != AssetEntryKind::directory;
    bool refresh = false;
    ImGui::PushID(local ? "ModelBindings" : "ProjectBindings");
    ImGui::TextWrapped("%s", local ? "Changes apply to all instances of this model."
                                    : "Project slots and component schemas. Save separately from the scene.");
    if (local) ImGui::TextWrapped("%.*s",int(model.size()),model.data());
    const char* action = other ? (page.dirty ? "Discard and open model slots" : "Open model slots") :
        page.dirty ? "Discard and reload" : "Reload";
    if (ImGui::Button(action)) {
        refresh = load(page,model) && !other;
        if (!local && refresh && audio && audio->initialized())
            (void)audio->reload_bindings(page.status);
    }
    if (!page.ready || page.target != model) {
        if (other && page.dirty) ImGui::TextWrapped("Opening will discard edits to %s",page.target.c_str());
        if (!page.status.empty()) ImGui::TextWrapped("%s",page.status.c_str());
        ImGui::PopID();
        return false;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!page.dirty);
    if (ImGui::Button(local ? "Save and apply" : "Save slots")) {
        if (page.saved.save(page.draft,page.status)) {
            page.dirty = false;
            refresh = true;
            if (local) {
                page.metadata = page.saved.model_slots();
                page.status = "Saved. The model will reload.";
            } else {
                register_schemas();
                if (!audio || !audio->initialized() || audio->reload_bindings(page.status))
                    page.status = "Saved. Restart Play for game-owned settings.";
            }
        }
    }
    ImGui::EndDisabled();
    if (page.dirty) { ImGui::SameLine(); ImGui::TextDisabled("Edited"); }
    if (!page.status.empty()) ImGui::TextWrapped("%s",page.status.c_str());
    if (!local) edit_schemas(picked ? selection : nullptr);
    auto& entries = page.draft.at("slots");
    const auto* clips = local ? renderer.find_model_animations(model) : nullptr;
    if (!local && editor_panels::tree("Built-in gameplay settings")) {
        ImGui::TextWrapped("Add missing settings, then Save slots and restart Play. Native game code can override defaults.");
        const auto focus_group = [&](const char* prefix) {
            page.first = 0;
            page.filter.fill(0);
            std::memcpy(page.filter.data(), prefix, std::strlen(prefix));
        };
        if (selected_node && ImGui::Button("Use selected object as player and spawn")) {
            entries["nane.player.node"] = {{"type","text"},{"value",format_scene_uuid(selected_node)}};
            page.dirty = true;
            focus_group("nane.player.");
        }
        for (const auto* prefix : {"nane.player.", "nane.movement.", "nane.camera.",
                                   "nane.animation.", "nane.noise.", "nane.ui."}) {
            if (ImGui::Button(prefix)) {
                page.dirty |= add_gameplay_defaults(entries, prefix);
                focus_group(prefix);
            }
        }
        ImGui::TreePop();
    }
    if (editor_panels::tree("Add slot",entries.empty()? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
        if (local && !page.metadata.skinned) {
            int choice = std::max(0,page.kind-1);
            constexpr std::array maps{"material","texture"};
            ImGui::Combo("Type",&choice,maps.data(),int(maps.size()));
            page.kind = choice+1;
            ImGui::TextDisabled("Animation slots require a model with a skeleton.");
        } else ImGui::Combo("Type",&page.kind,kinds.data(),local ? 3 : int(kinds.size()));
        const std::string_view type = kinds.at(static_cast<std::size_t>(page.kind));
        ImGui::InputText("Slot name",page.name.data(),page.name.size());
        if (local && type == "animation" && ImGui::BeginCombo("Clip slot",page.name.data())) {
            const auto select = [&](const std::string& id) {
                if (id.size() >= page.name.size()) return;
                if (ImGui::Selectable(id.c_str())) {
                    std::memcpy(page.name.data(),id.c_str(),id.size()+1);
                    if (entries.contains(id)) {
                        page.filter = page.name;
                        page.first = 0;
                    }
                }
            };
            const auto& project = project_.saved.document();
            if (project.contains("animation_sets")) {
                for (const auto& [set,spec] : project.at("animation_sets").items()) {
                    const auto& models = spec.at("assets");
                    if (std::ranges::none_of(models,[&](const Json& m) {
                            return m.get_ref<const std::string&>() == model;
                        })) continue;
                    ImGui::PushID(set.c_str());
                    ImGui::SeparatorText(set.c_str());
                    for (const auto& id : spec.at("clips")) select(id.get_ref<const std::string&>());
                    ImGui::PopID();
                }
            }
            if (!page.metadata.clips.empty()) {
                ImGui::SeparatorText("Model clips");
                for (const auto& id : page.metadata.clips) select(id);
            } else if (clips && !clips->empty()) {
                ImGui::SeparatorText("Model clips");
                for (const auto& clip : *clips) select(clip.name);
            }
            ImGui::EndCombo();
        }
        if (local && page.kind != 0) {
            if (page.metadata.materials.empty()) ImGui::InputInt("Material index",&page.index);
            else {
                page.index = std::clamp(page.index,0,static_cast<int>(page.metadata.materials.size())-1);
                if (ImGui::BeginCombo("Material",page.metadata.materials.at(page.index).c_str())) {
                    ImGuiListClipper list;
                    list.Begin(static_cast<int>(page.metadata.materials.size()));
                    list.IncludeItemByIndex(page.index);
                    while (list.Step()) {
                        for (int i=list.DisplayStart; i<list.DisplayEnd; ++i) {
                            if (ImGui::Selectable(page.metadata.materials.at(i).c_str(),page.index==i)) page.index=i;
                            if (page.index==i) ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
            }
            if (type == "texture") ImGui::Combo("Map",&page.channel,channels.data(),int(channels.size()));
        }
        const bool needs_asset = asset_kind(type);
        const bool compatible = picked && ProjectBindings::accepts_asset(type,selection->relative_display);
        if (needs_asset) {
            if (compatible) ImGui::TextWrapped("%s",selection->relative_display.c_str());
            else if (type=="animation") ImGui::TextWrapped("Select a compatible .naneanim clip in Assets.");
            else if (type=="texture") ImGui::TextWrapped("Select a .nanetexture.json map in Assets.");
            else if (type=="material") ImGui::TextWrapped("Select a .nanematerial.json file in Assets.");
            else ImGui::TextWrapped("Select a matching %.*s file in Assets.",int(type.size()),type.data());
        }
        ImGui::BeginDisabled(!*page.name.data() || entries.contains(page.name.data()) ||
                             entries.size() >= 16384 || (needs_asset && !compatible));
        if (ImGui::Button("Add")) {
            Json item{{"type",type},{"value",new_value(type,picked ? selection : nullptr)}};
            if (type=="choice") item["choices"] = {"Option 1","Option 2"};
            if (type=="shader") {
                // The catalog fits at most 16384 entries, so a free 16-bit ID exists.
                std::bitset<65536> used;
                for (const auto& slot : entries)
                    if (slot.at("type")=="shader") used.set(slot.at("value").get<std::uint16_t>());
                std::size_t next = 1;
                while (used.test(next)) ++next;
                item["value"]=next;
            }
            if (local && page.kind != 0) {
                item["index"] = page.index;
                if (type == "texture") item["channel"] = channels.at(static_cast<std::size_t>(page.channel));
            }
            entries[page.name.data()] = std::move(item);
            page.filter = page.name;
            page.name.fill(0);
            page.first = 0;
            page.dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputTextWithHint("##Search","Filter by slot, path or type",page.filter.data(),page.filter.size()))
        page.first = 0;
    constexpr std::size_t per_page = 12;
    std::size_t matches = 0;
    std::string remove;
    for (auto& [id,entry] : entries.items()) {
        auto& value = entry.at("value");
        const auto& kind = entry.at("type");
        const auto* label = string_of(entry,"label",id.c_str());
        const auto* query = page.filter.data();
        if (*query && id.find(query)==id.npos && !std::strstr(label,query) &&
            !std::strstr(kind.get_ref<const std::string&>().c_str(),query) &&
            !(value.is_string() && std::strstr(value.get_ref<const std::string&>().c_str(),query))) continue;
        const auto position = matches++;
        if (position < page.first || position >= page.first+per_page) continue;
        ImGui::PushID(id.c_str());
        ImGui::Separator();
        ImGui::TextWrapped("%s",label);
        ImGui::TextDisabled("%s",kind.get_ref<const std::string&>().c_str());
        if (local && kind != "animation") {
            ImGui::SameLine();
            const auto index = entry.at("index").get<std::size_t>();
            ImGui::TextDisabled("#%zu %s",index,string_of(entry,"channel",""));
            if (index < page.metadata.materials.size()) ImGui::TextWrapped("%s",page.metadata.materials[index].c_str());
        }
        if (entry.contains("help")) ImGui::TextWrapped("%s",string_of(entry,"help",""));
        page.dirty |= edit_value(entry,value,id);
        page.dirty |= edit_descriptor(entry);
        if (local && kind=="animation") page.dirty |= edit_events(entry,project_.saved.document());
        if (picked && ProjectBindings::accepts_asset(kind.get_ref<const std::string&>(),selection->relative_display)) {
            if (ImGui::SmallButton("Use selected")) { value = selection->relative_display; page.dirty = true; }
            ImGui::SameLine();
        }
        if (kind == "audio" && audio && audio->initialized()) {
            if (ImGui::SmallButton("Listen")) (void)audio->play_preview(value.get_ref<const std::string&>(),page.status);
            ImGui::SameLine();
            if (ImGui::SmallButton("Stop")) audio->stop_preview();
            ImGui::SameLine();
        }
        if (ImGui::SmallButton("Remove")) remove = id;
        ImGui::PopID();
    }
    if (!remove.empty()) { entries.erase(remove); page.dirty = true; --matches; }
    if (matches && page.first >= matches) page.first = (matches-1)/per_page*per_page;
    if (matches > per_page) {
        ImGui::BeginDisabled(!page.first);
        if (ImGui::Button("Previous")) page.first -= per_page;
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%zu-%zu / %zu",page.first+1,std::min(page.first+per_page,matches),matches);
        ImGui::SameLine();
        ImGui::BeginDisabled(page.first+per_page >= matches);
        if (ImGui::Button("Next")) page.first += per_page;
        ImGui::EndDisabled();
    }
    if (!matches) ImGui::TextDisabled("No matching slots.");
    ImGui::PopID();
    return refresh;
}
} // namespace nane
