#pragma once

#include "tools/isputnik/dispatch.h"
#include "tools/isputnik/project_session.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Stable owner-thread state. Switching selects an existing object; it never
// replaces a Session underneath workers, callbacks or an activity waiter.
struct ProjectTab {
  Session session;
  std::optional<sputnik::notebook::LoadedProjectModule> module;
  bool edit_mode = false;
  RuntimePumpDispatch runtime_dispatch;
  SessionActivityWaiter activity;
  std::uint64_t environment_generation = 1;
  sputnik::runtime::NotebookExports imported_values;
  std::set<sputnik::notebook::CellId> iteration_deferred;
  std::set<sputnik::notebook::CellId> iteration_ready;
};

class ProjectTabs {
public:
  explicit ProjectTabs(sputnik::notebook::LoadedProject project,
                       const std::string &initial_sheet = {},
                       const std::string &initial_module = {});
  ~ProjectTabs();
  ProjectTabs(const ProjectTabs &) = delete;
  ProjectTabs &operator=(const ProjectTabs &) = delete;

  ProjectTab &active() noexcept;
  const ProjectTab &active() const noexcept;
  const std::vector<std::unique_ptr<ProjectTab>> &tabs() const noexcept;
  std::size_t selected() const noexcept;
  bool switch_by(int delta);
  bool modified(std::size_t index) const;
  std::size_t modified_count() const;
  void save_active();
  // Explicit structure saves, independent of dirty editor buffers and Apply.
  // Creation selects a new stable tab; existing Sessions are never replaced.
  void create_sheet(const std::string &id, const std::string &title = {});
  void rename_sheet(const std::string &id, const std::string &title);
  // Move to the target's current position without saving source buffers.
  void move_sheet(const std::string &id, const std::string &target);
  void move_board(const std::string &id, const std::string &target);
  void delete_sheet(const std::string &id, const std::string &blank_id);
  void save_sheet_imports(const std::string &id, const std::string &json);
  using SheetRun = std::function<bool(ProjectTab &, const std::string &, std::size_t,
                                      const std::set<std::string> &)>;
  bool run_linked(ProjectTab &, const std::string &action, std::size_t index, const SheetRun &);
  bool sheet_has_cycle(const std::string &id) const;
  void create_module(const std::string &id);
  void rename_module(const std::string &id, const std::string &name);
  bool set_auto_import(const std::string &module_id, bool enabled);
  bool apply_active(bool force_all = false, bool show_running = false,
                    const EvaluationProgress &progress = {});
  std::string tab_bar() const;
  const sputnik::notebook::LoadedProject &project() const noexcept;
  std::uint64_t environment_generation() const noexcept;
  SessionActivityWaiter activity_waiter() const noexcept;
  void close_activity() noexcept;
  const sputnik::runtime::NotebookInputSnapshot &inputs() const noexcept { return *inputs_; }
  bool set_input(const std::string &id, const std::string &json);
  bool set_inputs(const std::map<std::string, std::string> &values, bool evaluate = true);
  bool set_cell_inputs(sputnik::notebook::CellId cell, const std::map<std::string, std::string> &values, bool evaluate = true);
  void save_cell_ui(sputnik::notebook::CellId cell, const std::string &json);
  // Persist a stable identity and migrate component bindings and local inputs.
  // Source buffers and runtime execution remain untouched.
  void set_cell_id(sputnik::notebook::CellId cell, sputnik::notebook::CellId replacement);
  void create_input(const sputnik::notebook::ProjectInput &input);
  void delete_input(const std::string &id);
  void save_board(const sputnik::notebook::ProjectBoard &board);
  void set_retain_cell_results(bool enabled);
  void set_resource_policy(const std::string &json);
  // Portable editor metadata is staged with source and published on Save.
  void set_bookmarks(const std::string &json);
  void save_bookmarks();
  const std::string *bookmarks() const noexcept;
  bool restore_inputs(const std::map<std::string, std::string> &values);
  void edit_component_data(const sputnik::notebook::ProjectComponentDataEdit &);
  void edit_audio(const sputnik::notebook::ProjectAudioEdit &edit);
  void edit_images(const sputnik::notebook::ProjectImageEdit &edit);
  void select_image(const std::string &sheet, const std::string &channel, std::size_t index);
  void add_dependency(const std::string &directory);
  void remove_dependency(const std::string &path);

private:
  void sort_module_tabs() noexcept;
  bool apply_tab(ProjectTab &, bool force_all, bool show_running, const EvaluationProgress &);
  void assign_inputs(ProjectTab &);
  void propagate_exports(const SheetRun &,
      const std::map<sputnik::notebook::CellId, std::uint64_t> &before);
  std::set<std::string> refresh_sheet_imports(ProjectTab &);
  const sputnik::notebook::ProjectSheet *sheet_for(const ProjectTab &) const;
  void require_idle() const;
  void attach_new_tab(ProjectTab *tab);
  std::unique_ptr<ProjectTab> make_sheet_tab(const sputnik::notebook::ProjectSheet &sheet);
  sputnik::notebook::LoadedProject project_;
  std::optional<std::string> bookmarks_;
  SessionActivityChannel activity_;
  std::vector<std::unique_ptr<ProjectTab>> tabs_;
  std::size_t selected_ = 0;
  std::uint64_t environment_generation_ = 1;
  std::vector<BundledModuleSource> environment_sources_;
  std::shared_ptr<const sputnik::runtime::NotebookInputSnapshot> inputs_;
};
