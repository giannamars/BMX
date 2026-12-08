#include <bmx_fba.H>

#include <AMReX.H>
#include <AMReX_ParallelDescriptor.H>
#include <AMReX_Print.H>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <bmx_chem.H>

#ifdef BMX_USE_LIBSBML
#include <sbml/SBMLDocument.h>
#include <sbml/SBMLReader.h>
#include <sbml/Model.h>
#include <sbml/Reaction.h>
#include <sbml/Species.h>
#include <sbml/SpeciesReference.h>
#include <sbml/Parameter.h>
// Some libSBML builds export the classes into the global namespace, others
// (e.g. the conda-forge build) keep them in libsbml. CMake feature-tests the
// installed headers (src/chemistry/CMakeLists.txt) and defines
// BMX_LIBSBML_HAS_NAMESPACE only when the namespace exists, so the
// unqualified uses below work with both layouts.
#ifdef BMX_LIBSBML_HAS_NAMESPACE
using namespace libsbml;
#endif  // BMX_LIBSBML_HAS_NAMESPACE
#endif  // BMX_USE_LIBSBML

#ifdef BMX_USE_ORTOOLS
#include "ortools/linear_solver/linear_solver.h"
#endif

namespace BMXFBA
{
namespace
{
  struct ReactionData
  {
    std::string id;
    std::vector<std::pair<int, double>> stoichiometry;
    double lower_bound = -std::numeric_limits<double>::infinity();
    double upper_bound = std::numeric_limits<double>::infinity();
    double objective_coefficient = 0.0;
  };

  struct FbaCache
  {
    std::string model_path;
    std::vector<std::string> metabolite_ids;
    std::unordered_map<std::string, int> metabolite_index;
    std::vector<ReactionData> reactions;
    // Per-metabolite LP row adjacency: metabolite_terms[m] holds
    // (reaction index, coefficient) pairs in reaction-ascending order --
    // exactly the SetCoefficient call sequence the LP row build for
    // metabolite m needs. Built once at load from the stoichiometry
    // vectors; turns the LP row build from O(n_metabolites x n_reactions)
    // into O(n_metabolites + nnz).
    std::vector<std::vector<std::pair<int, double>>> metabolite_terms;
    std::unordered_map<std::string, std::string> lower_bound_ids;
    std::unordered_map<std::string, std::string> upper_bound_ids;
    std::unordered_map<std::string, double> parameter_values;
    std::unordered_map<std::string, double> objective_coefficients;
    bool objective_is_maximize = true;
    bool ready = false;
  };

  FbaCache cache;

  // ---------------------------------------------------------------------
  // Exchange-flux ledger state. s_exchange_indices/ids are built once at
  // init (every reaction whose id starts with "R_Ex_" or "EX_"). Each
  // successful per-particle LP adds its mass-weighted exchange moles into
  // s_step_mol; write_exchange_fluxes MPI-reduces the vector, appends the
  // sparse long-format rows, moves the totals into s_cum_mol and resets
  // s_step_mol. Sign convention: positive = net secretion into the medium
  // (LP flux sign for exchange reactions written "met -->").
  // ---------------------------------------------------------------------
  std::vector<int> s_exchange_indices;
  std::vector<std::string> s_exchange_ids;
  std::vector<Real> s_step_mol;
  std::vector<Real> s_cum_mol;
  // Index into cache.reactions of the mesh-coupled glucose exchange
  // reaction (the mesh_exchange_map entry with mesh_component == 0); -1
  // until built. Lets compute_fba_growth form the effective glucose uptake
  // bound (the LP solve-cache key) without constructing an MPSolver.
  int s_glucose_exchange_index = -1;
  // Same for the mesh-coupled NH4+ exchange (mesh_component == 4).
  int s_nh4_exchange_index = -1;
  // Indices into cache.reactions of every reaction carrying a nonzero
  // objective coefficient (collected at load). The lexicographic
  // canonicalization requires exactly one; see
  // apply_lexicographic_canonicalization.
  std::vector<int> s_objective_reaction_indices;

  void build_exchange_index();

  std::string xml_attribute(const std::string& line, const std::string& attribute);
  void parse_sbml_metadata(const std::string& path);
#ifdef BMX_USE_LIBSBML
  void load_cache_from_model(const Model* model);
#endif
  void print_exchange_bounds();
  double specific_flux_cap_from_concentration(double concentration_mol_per_cm3,
                                             double cell_area_cm2,
                                             double cell_volume_cm3);
  [[maybe_unused]] double concentration_source_from_flux(double flux_mmol_per_gdw_hr,
                                                         double cell_mass_gdw,
                                                         double grid_volume_cm3);
  void append_fba_debug_row(Real time,
                            int particle_id,
                            int cell_type,
                            double a_in,
                            double a_out,
                            double uptake_limit,
                            double mu_hr,
                            double objective_value,
                            const std::unordered_map<std::string, double>& flux_by_id);
  Real run_ortools_smoke_test();
#ifdef BMX_USE_ORTOOLS
  void build_parametric_regions();
#endif

  // ---------------------------------------------------------------------
  // KEGG exchange reaction -> BMX mesh species mapping. This table is the
  // extension point for coupling additional metabolites (e.g. O2, CO2) or
  // additional cell types: add rows mapping an exchange reaction to the
  // mesh component index it depletes/replenishes. Coupled: glucose
  // (KEGG C00031 -> mesh component 0, "A") and NH4+ (KEGG C01342 ->
  // mesh component 4, "N"; the slot the input formerly labeled "F").
  // The BACTERIAL E-path increment (chemistry kernel dE1/dE2) shares
  // slot 4's p_vals position but is identically zero for both cell
  // types, leaving the slot free for the FBA NH4 increment.
  // ---------------------------------------------------------------------
  struct MeshExchangeSpec
  {
    const char* exchange_reaction;
    int mesh_component;
  };

  static const std::vector<MeshExchangeSpec> mesh_exchange_map = {
    {"R_Ex_C00031", 0},   // D-glucose -> species A
    {"R_Ex_C01342", 4},   // NH4+ -> species N (mesh slot 4)
  };

  // ---------------------------------------------------------------------
  // Uptake cap (mmol/gDW/hr) limiting how fast a particle may import a
  // coupled metabolite from the medium, given the local mesh
  // concentration. Runtime-selectable laws (chem_species.fba_uptake_law,
  // fba_nh4_uptake_law):
  //   linear: transfer_rate [cm/s] * area [cm2] * [C] [mol/cm3]
  //           -> mol/s -> mmol/hr / cell mass [gDW]
  //   monod : v_max [mmol/gDW/hr] * C/(K + C), C = [A] [mol/cm3]
  //           (glucose only; NH4 is linear-or-none)
  // Secretion is never capped (the LP's upper bound stays unlimited);
  // only the uptake direction is kinetically limited, as in COMETS.
  // ---------------------------------------------------------------------
  enum class CoupledMetabolite { glucose, nh4 };

  double
  specific_flux_cap_from_concentration(double concentration_mol_per_cm3,
                                       double cell_area_cm2,
                                       double cell_volume_cm3,
                                       CoupledMetabolite metabolite)
  {
    constexpr double seconds_per_hour = 3600.0;
    constexpr double mmol_per_mol = 1000.0;

    const double positive_concentration = std::max(concentration_mol_per_cm3, 0.0);
    const double positive_area = std::max(cell_area_cm2, 0.0);
    const double positive_volume = std::max(cell_volume_cm3, std::numeric_limits<double>::min());
    const double cell_mass_gdw = positive_volume * BMXChemistry::fba_gdw_density;

    if (metabolite == CoupledMetabolite::glucose && BMXChemistry::fba_uptake_is_monod) {
      return BMXChemistry::fba_v_max * positive_concentration /
             (BMXChemistry::fba_monod_K + positive_concentration);
    }

    const double transfer_rate = (metabolite == CoupledMetabolite::glucose)
      ? BMXChemistry::fba_transfer_rate
      : BMXChemistry::fba_nh4_transfer_rate;

    const double total_uptake_mol_per_s =
      transfer_rate * positive_area * positive_concentration;

    return total_uptake_mol_per_s * seconds_per_hour * mmol_per_mol / cell_mass_gdw;
  }

  double
  concentration_source_from_flux(double flux_mmol_per_gdw_hr,
                                 double cell_mass_gdw,
                                 double grid_volume_cm3)
  {
    constexpr double seconds_per_hour = 3600.0;
    constexpr double cm3_per_mol = 1000.0;

    const double positive_mass = std::max(cell_mass_gdw, std::numeric_limits<double>::min());
    const double positive_grid_volume = std::max(grid_volume_cm3, std::numeric_limits<double>::min());
    const double total_flux_mol_per_s = flux_mmol_per_gdw_hr / (seconds_per_hour * cm3_per_mol) * positive_mass;
    return total_flux_mol_per_s / positive_grid_volume;
  }

  void
  append_fba_debug_row(Real time,
                       int particle_id,
                       int cell_type,
                       double a_in,
                       double a_out,
                       double uptake_limit,
                       double mu_hr,
                       double objective_value,
                       const std::unordered_map<std::string, double>& flux_by_id)
  {
    static bool header_written = false;
    static std::ofstream out;

    if (!out.is_open()) {
      // Per-rank file: this row is written by every rank that owns fungi
      // particles, so a shared name would clobber across ranks.
      char filename[64];
      std::snprintf(filename, sizeof(filename), "fba_tracking.rank%05d.csv",
                    amrex::ParallelDescriptor::MyProc());
      out.open(filename, std::ios::out | std::ios::trunc);
    }

    if (!out.is_open()) {
      return;
    }

    if (!header_written) {
      out << "time,particle_id,cell_type,a_in,a_out,uptake_limit,mu_hr,objective_value"
          << ",R_Ex_C00031,R_Ex_C00001,R_Ex_C00007,R_Ex_C00009,R_Ex_C00059,R_Ex_C01342,R_Ex_CHEBI29033"
          << '\n';
      header_written = true;
    }

    const auto flux_value = [&flux_by_id](const std::string& reaction_id) {
      const auto it = flux_by_id.find(reaction_id);
      return it == flux_by_id.end() ? 0.0 : it->second;
    };

    out << std::setprecision(17)
        << time << ','
        << particle_id << ','
        << cell_type << ','
        << a_in << ','
        << a_out << ','
        << uptake_limit << ','
        << mu_hr << ','
        << objective_value << ','
        << flux_value("R_Ex_C00031") << ','
        << flux_value("R_Ex_C00001") << ','
        << flux_value("R_Ex_C00007") << ','
        << flux_value("R_Ex_C00009") << ','
        << flux_value("R_Ex_C00059") << ','
        << flux_value("R_Ex_C01342") << ','
        << flux_value("R_Ex_CHEBI29033")
        << '\n';
    out.flush();
  }

#ifdef BMX_USE_LIBSBML
  std::string
  xml_attribute(const std::string& line, const std::string& attribute)
  {
    const std::string key = attribute + "=\"";
    const std::size_t begin = line.find(key);
    if (begin == std::string::npos) {
      return {};
    }

    const std::size_t value_begin = begin + key.size();
    const std::size_t value_end = line.find('"', value_begin);
    if (value_end == std::string::npos) {
      return {};
    }

    return line.substr(value_begin, value_end - value_begin);
  }

  void
  parse_sbml_metadata(const std::string& path)
  {
    cache.lower_bound_ids.clear();
    cache.upper_bound_ids.clear();
    cache.parameter_values.clear();
    cache.objective_coefficients.clear();
    cache.objective_is_maximize = true;

    std::ifstream input(path);
    if (!input) {
      amrex::Abort("Failed to open SBML file for metadata parsing: " + path);
    }

    std::string line;
    while (std::getline(input, line)) {
      if (line.find("<parameter") != std::string::npos) {
        const std::string parameter_id = xml_attribute(line, "id");
        const std::string parameter_value = xml_attribute(line, "value");
        if (!parameter_id.empty() && !parameter_value.empty()) {
          cache.parameter_values[parameter_id] = std::stod(parameter_value);
        }
      }

      if (line.find("<reaction") != std::string::npos) {
        const std::string reaction_id = xml_attribute(line, "id");
        if (!reaction_id.empty()) {
          const std::string lower_id = xml_attribute(line, "fbc:lowerFluxBound");
          const std::string upper_id = xml_attribute(line, "fbc:upperFluxBound");
          if (!lower_id.empty()) {
            cache.lower_bound_ids[reaction_id] = lower_id;
          }
          if (!upper_id.empty()) {
            cache.upper_bound_ids[reaction_id] = upper_id;
          }
        }
      }

      if (line.find("<fbc:objective") != std::string::npos) {
        const std::string type = xml_attribute(line, "fbc:type");
        cache.objective_is_maximize = (type != "minimize");
      }

      if (line.find("<fbc:fluxObjective") != std::string::npos) {
        const std::string reaction_id = xml_attribute(line, "fbc:reaction");
        const std::string coefficient = xml_attribute(line, "fbc:coefficient");
        if (!reaction_id.empty()) {
          const double value = coefficient.empty() ? 1.0 : std::stod(coefficient);
          cache.objective_coefficients[reaction_id] += value;
        }
      }
    }
  }

  void
  load_cache_from_model(const Model* model)
  {
    cache.metabolite_ids.clear();
    cache.metabolite_index.clear();
    cache.reactions.clear();
    s_objective_reaction_indices.clear();
    cache.metabolite_terms.clear();
    cache.objective_coefficients.clear();
    cache.objective_is_maximize = true;

    const unsigned int num_species = model->getNumSpecies();
    cache.metabolite_ids.reserve(num_species);
    for (unsigned int i = 0; i < num_species; ++i) {
      const Species* species = model->getSpecies(i);
      if (!species) {
        continue;
      }

      const std::string species_id = species->getId();
      if (species_id.empty()) {
        continue;
      }

      cache.metabolite_index.emplace(species_id, static_cast<int>(cache.metabolite_ids.size()));
      cache.metabolite_ids.push_back(species_id);
    }

    const unsigned int num_reactions = model->getNumReactions();
    cache.reactions.reserve(num_reactions);

    for (unsigned int i = 0; i < num_reactions; ++i) {
      const Reaction* reaction = model->getReaction(i);
      if (!reaction) {
        continue;
      }

      ReactionData data;
      data.id = reaction->getId();

      const double default_lower = reaction->getReversible() ? -1000.0 : 0.0;
      const double default_upper = 1000.0;
      const auto lower_id_iter = cache.lower_bound_ids.find(data.id);
      if (lower_id_iter != cache.lower_bound_ids.end()) {
        const auto value_iter = cache.parameter_values.find(lower_id_iter->second);
        data.lower_bound = (value_iter != cache.parameter_values.end()) ? value_iter->second : default_lower;
      } else {
        data.lower_bound = default_lower;
      }

      const auto upper_id_iter = cache.upper_bound_ids.find(data.id);
      if (upper_id_iter != cache.upper_bound_ids.end()) {
        const auto value_iter = cache.parameter_values.find(upper_id_iter->second);
        data.upper_bound = (value_iter != cache.parameter_values.end()) ? value_iter->second : default_upper;
      } else {
        data.upper_bound = default_upper;
      }

      const unsigned int num_reactants = reaction->getNumReactants();
      for (unsigned int j = 0; j < num_reactants; ++j) {
        const SpeciesReference* species_reference = reaction->getReactant(j);
        if (!species_reference) {
          continue;
        }

        const auto found = cache.metabolite_index.find(species_reference->getSpecies());
        if (found == cache.metabolite_index.end()) {
          continue;
        }

        data.stoichiometry.emplace_back(found->second, -species_reference->getStoichiometry());
      }

      const unsigned int num_products = reaction->getNumProducts();
      for (unsigned int j = 0; j < num_products; ++j) {
        const SpeciesReference* species_reference = reaction->getProduct(j);
        if (!species_reference) {
          continue;
        }

        const auto found = cache.metabolite_index.find(species_reference->getSpecies());
        if (found == cache.metabolite_index.end()) {
          continue;
        }

        data.stoichiometry.emplace_back(found->second, species_reference->getStoichiometry());
      }

      cache.reactions.push_back(std::move(data));
    }

    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      auto& reaction = cache.reactions[reaction_index];
      const auto coefficient_iter = cache.objective_coefficients.find(reaction.id);
      if (coefficient_iter != cache.objective_coefficients.end()) {
        reaction.objective_coefficient = coefficient_iter->second;
      }
      if (reaction.objective_coefficient != 0.0) {
        s_objective_reaction_indices.push_back(static_cast<int>(reaction_index));
      }
    }

    // Per-metabolite LP row adjacency (see FbaCache::metabolite_terms).
    // Appending each stoichiometry term to its metabolite's list while
    // walking reactions in order reproduces, for every metabolite, the
    // reaction-ascending SetCoefficient sequence of the per-metabolite
    // scan it replaces in solve_lp_at_bound.
    cache.metabolite_terms.assign(cache.metabolite_ids.size(), {});
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      for (const auto& term : cache.reactions[reaction_index].stoichiometry) {
        if (term.first >= 0 &&
            static_cast<std::size_t>(term.first) < cache.metabolite_terms.size()) {
          cache.metabolite_terms[term.first].emplace_back(static_cast<int>(reaction_index),
                                                          term.second);
        }
      }
    }

    struct ExchangeOverride
    {
      const char* reaction_id;
      double uptake_limit;
    };

    // Medium uptake limits (mmol/gDW/hr) for exchanges NOT coupled to the
    // mesh. Glucose (R_Ex_C00031) is intentionally absent: its uptake bound
    // is set dynamically per solve -- the kinetic law from local mesh [A]
    // (chem_species.fba_uptake_law = linear/monod) or, with law = none, the
    // SBML model's own native bound (R_Ex_C00031_lower_bound = -1.0).
    // Secretion is never limited here (upper bounds untouched).
    // Edit this table if you want to remap BMX's A/B/C/D/E/F species to
    // different KEGG exchange reactions or change the uptake limits.
    // NOTE: entries whose limit is 1000.0 are no-ops for this SBML file
    // (cobra_default_lb = -1000) and only document the intended medium.
    static constexpr ExchangeOverride exchange_overrides[] = {
      {"R_Ex_C00007", 1000.0},
      {"R_Ex_C01342", 1000.0},
      {"R_Ex_C00009", 1000.0},
      {"R_Ex_C00001", 1000.0},
      {"R_Ex_C00059", 1000.0},
      {"R_Ex_CHEBI29033", 1000.0},
    };

    for (const auto& override_entry : exchange_overrides) {
      const auto reaction_iter = std::find_if(
        cache.reactions.begin(), cache.reactions.end(),
        [&override_entry](const ReactionData& reaction_data) { return reaction_data.id == override_entry.reaction_id; });
      if (reaction_iter == cache.reactions.end()) {
        continue;
      }

      reaction_iter->lower_bound = std::max(reaction_iter->lower_bound, -override_entry.uptake_limit);
    }

    if (cache.objective_coefficients.empty()) {
      const std::string biomass_reaction_id = "R_treebiomasspseudoreaction";
      cache.objective_coefficients[biomass_reaction_id] = 1.0;
      for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
        if (cache.reactions[reaction_index].id == biomass_reaction_id) {
          cache.reactions[reaction_index].objective_coefficient = 1.0;
          s_objective_reaction_indices.push_back(static_cast<int>(reaction_index));
        }
      }
    }

    // pFBA canonicalization (apply_pfba_canonicalization) pins the
    // objective at its stage-1 optimum through one row, which needs
    // exactly one objective reaction.
    if (s_objective_reaction_indices.size() != 1 && BMXChemistry::fba_pfba) {
      amrex::Print() << "FBA model has "
                     << s_objective_reaction_indices.size()
                     << " objective reactions; pFBA canonicalization requires"
                     << " exactly one -- disabled" << std::endl;
    }

    cache.ready = true;
  }

  void
  print_exchange_bounds()
  {
    const std::vector<std::string> selected_ids = {
      "R_Ex_C00031",
      "R_Ex_C00007",
      "R_Ex_C01342",
      "R_Ex_C00009",
      "R_Ex_C00001",
      "R_Ex_C00059",
      "R_Ex_CHEBI29033"
    };

    amrex::Print() << "FBA exchange bounds (selected IDs):" << std::endl;
    for (const auto& reaction_id : selected_ids) {
      const auto it = std::find_if(
        cache.reactions.begin(), cache.reactions.end(),
        [&reaction_id](const ReactionData& reaction) {
          return reaction.id == reaction_id;
        });

      if (it == cache.reactions.end()) {
        amrex::Print() << "  " << reaction_id << " missing" << std::endl;
        continue;
      }

      amrex::Print() << "  " << it->id
                     << " lower=" << it->lower_bound
                     << " upper=" << it->upper_bound
                     << std::endl;
    }
  }

  void
  build_exchange_index()
  {
    s_exchange_indices.clear();
    s_exchange_ids.clear();
    s_step_mol.clear();
    s_cum_mol.clear();

    for (std::size_t i = 0; i < cache.reactions.size(); ++i) {
      const std::string& id = cache.reactions[i].id;
      // Same exchange-reaction naming rule as the fba_debug flux summary.
      if (id.rfind("R_Ex_", 0) != 0 && id.rfind("EX_", 0) != 0) {
        continue;
      }
      s_exchange_indices.push_back(static_cast<int>(i));
      s_exchange_ids.push_back(id);
    }

    s_step_mol.assign(s_exchange_indices.size(), 0.0);
    s_cum_mol.assign(s_exchange_indices.size(), 0.0);

    // Locate the mesh-coupled exchange reactions (the solve-cache key
    // sources in compute_fba_growth).
    s_glucose_exchange_index = -1;
    s_nh4_exchange_index = -1;
    for (std::size_t i = 0; i < cache.reactions.size(); ++i) {
      for (const auto& exchange_spec : mesh_exchange_map) {
        if (cache.reactions[i].id != exchange_spec.exchange_reaction) {
          continue;
        }
        if (exchange_spec.mesh_component == 0) {
          s_glucose_exchange_index = static_cast<int>(i);
        } else if (exchange_spec.mesh_component == 4) {
          s_nh4_exchange_index = static_cast<int>(i);
        }
      }
    }

    amrex::Print() << "FBA exchange-flux ledger tracking "
                   << s_exchange_indices.size() << " exchange reactions" << std::endl;
  }
#endif

#ifdef BMX_USE_ORTOOLS
  Real
  run_ortools_smoke_test()
  {
    amrex::Print() << "==================================================" << std::endl;
    amrex::Print() << "BMX OR-Tools smoke test: starting tiny LP solve" << std::endl;
    amrex::Print() << "==================================================" << std::endl;

    operations_research::MPSolver solver(
      "bmx_fba_smoke_test",
      operations_research::MPSolver::GLOP_LINEAR_PROGRAMMING);

    const double infinity = solver.infinity();
    auto* x = solver.MakeNumVar(0.0, infinity, "x");
    auto* y = solver.MakeNumVar(0.0, infinity, "y");

    auto* c0 = solver.MakeRowConstraint(-infinity, 14.0, "c0");
    c0->SetCoefficient(x, 1.0);
    c0->SetCoefficient(y, 2.0);

    auto* c1 = solver.MakeRowConstraint(0.0, infinity, "c1");
    c1->SetCoefficient(x, 3.0);
    c1->SetCoefficient(y, -1.0);

    auto* c2 = solver.MakeRowConstraint(-infinity, 2.0, "c2");
    c2->SetCoefficient(x, 1.0);
    c2->SetCoefficient(y, -1.0);

    auto* objective = solver.MutableObjective();
    objective->SetCoefficient(x, 3.0);
    objective->SetCoefficient(y, 4.0);
    objective->SetMaximization();

    const auto status = solver.Solve();
    if (status != operations_research::MPSolver::OPTIMAL) {
      amrex::Abort("OR-Tools smoke LP failed to solve to optimality");
    }

    amrex::Print() << "BMX OR-Tools smoke test: solver status OPTIMAL" << std::endl;

    const Real objective_value = objective->Value();
    amrex::Print() << "BMX OR-Tools smoke test objective = "
                   << objective_value << std::endl;
    amrex::Print() << "==================================================" << std::endl;
    return objective_value;
  }
#endif

#ifdef BMX_USE_ORTOOLS
  // Exchange-flux ledger accumulation shared by the fresh-solve and
  // cached-solve paths of compute_fba_growth: add this particle's
  // mass-weighted exchange moles, with exchange_fluxes aligned to
  // s_exchange_ids. LP flux sign is kept (positive = net secretion into
  // the medium, negative = net uptake). Only the precomputed nonzero
  // entries are visited (nonzero_flux_indices holds the ascending indices
  // with |flux| >= 1e-12, mirroring the debug-summary threshold that
  // treats smaller contributions as numerical dust); the index list makes
  // the per-particle cost O(nonzero fluxes) instead of O(all exchanges),
  // which matters at colony scale.
  void
  accumulate_exchange_ledger(const std::vector<double>& exchange_fluxes,
                             const std::vector<int>& nonzero_flux_indices,
                             Real particle_volume, Real dt)
  {
    const double mass_gdw = particle_volume * BMXChemistry::fba_gdw_density;
    const double step_hours = dt / Real(3600.0);
    if (mass_gdw > 0.0) {
      for (const int k : nonzero_flux_indices) {
        const double flux_value = exchange_fluxes[k];
        if (std::abs(flux_value) < 1.0e-12) {
          continue;
        }
        s_step_mol[k] += flux_value * 1.0e-3 * mass_gdw * step_hours;
      }
    }
  }
#endif

#ifdef BMX_USE_ORTOOLS
  // ---------------------------------------------------------------------
  // Result of one LP solve at a fixed glucose lower bound. `optimal`
  // reflects the solver status (OPTIMAL); `finite` additionally requires
  // the two consumed values (objective, glucose exchange) to be finite.
  // Callers must treat !optimal || !finite as "no usable solve".
  // ---------------------------------------------------------------------
  struct FbaSolution
  {
    bool optimal = false;
    bool finite = false;
    double objective = 0.0;
    // Signed specific glucose exchange (mmol/gDW/hr), + = net uptake.
    double glucose_exchange = 0.0;
    // Signed specific NH4+ exchange (mmol/gDW/hr), same convention;
    // extracted whenever the model has the mesh-coupled NH4 exchange
    // reaction (the LP value at its effective bound, native when the
    // NH4 uptake law is "none").
    double nh4_exchange = 0.0;
    // Glucose variable's LP reduced cost at the solved bound; the dual
    // certificate for the bounds-parametric cache (dz/du == -s_glc on a
    // region with no interior breakpoint).
    double glucose_reduced_cost = 0.0;
    std::vector<double> fluxes;           // cache.reactions order
    std::vector<double> exchange_fluxes;  // s_exchange_ids order
    // Ascending indices into exchange_fluxes with |flux| >= 1e-12.
    std::vector<int> exchange_nnz;
    // Stage-1 per-variable basis state (cache.reactions order), captured
    // right after the biomass solve: MPSolver::BasisStatus of each
    // reaction variable and its reduced cost. Consumed by
    // apply_lexicographic_canonicalization's stage-1 reduced-cost fixing
    // (manylp: nonbasics with |reduced cost| > dual_tol are determined in
    // every optimal solution, so fixing them carves out exactly the
    // optimal face).
    std::vector<int> stage1_status;
    std::vector<double> stage1_reduced_cost;
    // Final-stage certificate data for the k-D region admission (D2): the
    // lexicographic stage that produced the returned fluxes (1 plain FBA,
    // 2 pFBA, 3 tie-break), that stage's optimal objective value, and the
    // final stage's reduced costs of the parametric exchange columns (in
    // s_param_indices order). manylp certifies the final basis with the
    // final objective; the region build compares the affine map's
    // objective slopes against these anchor duals.
    int final_stage = 1;
    double objective_final = 0.0;
    std::vector<double> param_reduced_cost_final;
  };

  // ---------------------------------------------------------------------
  // Bit-exact pseudo-random weights for the lexicographic tie-break
  // stage. manylp draws the "generic" tie-break vector from numpy's
  // default_rng(seed).uniform(-1, 1); numpy's generator has no C++
  // equivalent and std::uniform_real_distribution is not reproducible
  // across standard library implementations, so the mechanism (a fixed
  // seeded vector over all columns; unique vertex with probability one)
  // is ported on a splitmix64 integer stream instead: identical weights
  // on every rank, platform and standard library for a given column
  // order.
  // ---------------------------------------------------------------------
  inline double
  splitmix64_weight(std::uint64_t& state)
  {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= (z >> 31);
    // Top 53 bits -> [0,1) -> [-1,1), matching manylp's weight range.
    return static_cast<double>(z >> 11) * (2.0 / 9007199254740992.0) - 1.0;
  }

  // Active parametric dimensions, in registry order: reaction indices of
  // the coupled exchanges whose uptake law is not "none". D2 couples
  // glucose only; D3 appends NH4 (mesh slot 4). Zero active dims (all
  // laws "none") is a valid state: the LP is then constant and the
  // single stored anchor solve serves every call (defect D9: active-dim
  // awareness from day one). Declared here because the solve and
  // canonicalization machinery below captures per-param certificate
  // duals in this order. Filled by rebuild_param_registry() at init;
  // empty until then.
  std::vector<int> s_param_indices;

  // ---------------------------------------------------------------------
  // Lexicographic canonicalization (stages 2 and 3), following manylp
  // (Cumbo 2026) repair.py. After the biomass LP reaches its optimum z*
  // (stage 1, the main solve in solve_lp_at_bound):
  //   stage 2: minimize the L1 norm of the flux vector on the stage-1
  //     optimal face (pFBA, Lewis 2010);
  //   stage 3: select a unique vertex of the L1-optimal face with a
  //     fixed seeded pseudo-random objective over every column.
  // The stage transition is reduced-cost fixing: after stage k, every
  // nonbasic variable with |reduced cost| > dual_tol is fixed at its
  // current value, which by LP duality carves out exactly the optimal
  // face (variables with nonzero reduced cost are determined in every
  // optimal solution), so stage k+1 optimizes over that face with NO
  // objective-bound row added -- the LP never grows or becomes more
  // degenerate. (This replaces the earlier pin-row pFBA, whose 1e-6
  // relative slack existed precisely because a pin row preserves the
  // optimal face only up to a slab.)
  //
  // Splitting each reaction flux v_i into nonnegative forward/reverse
  // parts (v_i = f_i - r_i) makes the L1 norm linear: minimize
  // sum(f_i + r_i), which never leaves both parts of a reaction
  // positive. At that optimum the degenerate loop fluxes the solver
  // otherwise parks on arbitrary internal reactions (the +/-1000
  // pseudo-bound optima) collapse to zero. On the L1-optimal face the
  // split parts are canonical (min(f_i, r_i) = 0), so the stage-3
  // tie-break selects a single vertex with probability one,
  // deterministically for a given seed: exchange fluxes (O2/H2O/H+)
  // become reproducible instead of solver-arbitrary.
  //
  // The growth rate (stage-1 objective, returned verbatim) and the
  // glucose exchange (nonbasic at its bound with nonzero reduced cost
  // at the stage-1 optimum, hence fixed through stages 2 and 3) are
  // unchanged to solver tolerance. On any stage failure the previous
  // stage's solution is kept unchanged (warn once). All rows in this LP
  // are equalities, so -- unlike manylp, which also fixes nonbasic row
  // logicals -- only columns can carry fixings here.
  // ---------------------------------------------------------------------
  void
  apply_lexicographic_canonicalization(
    const std::vector<std::pair<int, double>>& bound_overrides,
    FbaSolution& solution)
  {
    static bool s_pfba_warned = false;
    static bool s_tiebreak_warned = false;
    // dual_tol * scales[k] with scales[k] = max(1, max|c_k|) = 1 for all
    // three stages (biomass coefficients 0/1, L1 coefficients 0/1,
    // seeded weights in [-1,1)) -- manylp lp.objective_scales().
    const double dual_tol = 1.0e-9;

    operations_research::MPSolver solver(
      "bmx_fba_lex_lp",
      operations_research::MPSolver::GLOP_LINEAR_PROGRAMMING);

    // manylp runs HiGHS with presolve off (repair.py __init__); GLOP's
    // presolve switch is use_preprocessing, and it is load-bearing here:
    // with it on, GLOP's presolved solutions carry no usable basis (every
    // column reports FREE) and the phase-1 path misreads the exact-bound
    // fixing sets as infeasible. The feasibility tolerances stay at GLOP's
    // defaults: at HiGHS's 1e-9, GLOP's own simplex arithmetic noise exceeds
    // the tolerance and it declares these feasible LPs PRIMAL_INFEASIBLE
    // (verified standalone on the dumped models). The reduced-cost fixing
    // threshold below remains 1e-9, as in manylp.
    if (!solver.SetSolverSpecificParametersAsString("use_preprocessing: false")) {
      static bool s_glop_params_warned = false;
      if (!s_glop_params_warned) {
        amrex::Print() << "bmx_fba: GLOP parameter string rejected; using defaults"
                       << std::endl;
        s_glop_params_warned = true;
      }
    }

    const double infinity = solver.infinity();
    std::vector<operations_research::MPVariable*> flux_variables;
    flux_variables.reserve(cache.reactions.size());
    // Split variables holding |v_i| = f_i - r_i with f_i, r_i >= 0, so
    // sum(f_i + r_i) equals the L1 norm at any optimum. Reverse parts are
    // only needed for reactions whose lower bound admits negative flux.
    std::vector<operations_research::MPVariable*> forward_variables;
    std::vector<operations_research::MPVariable*> reverse_variables;
    forward_variables.reserve(cache.reactions.size());
    reverse_variables.resize(cache.reactions.size(), nullptr);

    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      const auto& reaction = cache.reactions[reaction_index];
      double lower_bound = std::isfinite(reaction.lower_bound) ? reaction.lower_bound : -infinity;
      const double upper_bound = std::isfinite(reaction.upper_bound) ? reaction.upper_bound : infinity;

      for (const auto& bound_override : bound_overrides) {
        if (bound_override.first == static_cast<int>(reaction_index)) {
          lower_bound = bound_override.second;
        }
      }

      flux_variables.push_back(solver.MakeNumVar(lower_bound, upper_bound, reaction.id));
      // Split parts with manylp's exact bounds (compile_fba: f in
      // [max(lb,0), max(ub,0)], r in [max(-ub,0), max(-lb,0)]). The finite
      // upper bounds are load-bearing: with [0, inf) parts the ray
      // (f, r) -> (v + t, t) keeps every row satisfied and leaves the stage-3
      // objective unbounded for any unpinned pair whose weights sum
      // negative. Bounds stay wide enough that f + r = |v| remains
      // attainable, so the stage-2 L1 optimum is unchanged.
      const double forward_lb = std::max(lower_bound, 0.0);
      const double forward_ub = std::max(upper_bound, 0.0);
      forward_variables.push_back(solver.MakeNumVar(forward_lb, forward_ub, ""));
      if (lower_bound < 0.0) {
        reverse_variables[reaction_index] = solver.MakeNumVar(
          std::max(-upper_bound, 0.0), std::max(-lower_bound, 0.0), "");
      }
    }

    // Mass-balance rows: identical variable sequence and SetCoefficient
    // order as the stage-1 build.
    for (std::size_t metabolite_index = 0; metabolite_index < cache.metabolite_ids.size(); ++metabolite_index) {
      auto* constraint = solver.MakeRowConstraint(0.0, 0.0, cache.metabolite_ids[metabolite_index]);
      for (const auto& term : cache.metabolite_terms[metabolite_index]) {
        constraint->SetCoefficient(flux_variables[term.first], term.second);
      }
    }

    // Split rows v_i - f_i + r_i = 0. (The stage objectives are set after
    // the stage-1 fixings below.)
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      auto* constraint = solver.MakeRowConstraint(0.0, 0.0);
      constraint->SetCoefficient(flux_variables[reaction_index], 1.0);
      constraint->SetCoefficient(forward_variables[reaction_index], -1.0);
      if (reverse_variables[reaction_index]) {
        constraint->SetCoefficient(reverse_variables[reaction_index], 1.0);
      }
    }

    // Stage-1 reduced-cost fixing: carve out the exact biomass-optimal
    // face. Variables already at lb == ub are excluded (their reduced
    // cost carries no information); a free nonbasic always has zero
    // reduced cost at an optimum but is skipped defensively.
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      const auto stage_status = static_cast<operations_research::MPSolver::BasisStatus>(
        solution.stage1_status[reaction_index]);
      if (stage_status == operations_research::MPSolver::BASIC ||
          stage_status == operations_research::MPSolver::FREE) {
        continue;
      }
      if (!(std::abs(solution.stage1_reduced_cost[reaction_index]) > dual_tol)) {
        continue;
      }
      auto* variable = flux_variables[reaction_index];
      const double lower = variable->lb();
      const double upper = variable->ub();
      if (!(lower < upper)) {
        continue;
      }
      // Fix at the exact bound the nonbasic sits on, not at its
      // tolerance-noisy solution value: the fixed set must satisfy the
      // mass-balance rows consistently for glop's phase-1 (the lesson of
      // the pin-row slack: glop cannot resolve feasible sets that live
      // near its own ~1e-9 tolerance). HiGHS nonbasics sit exactly on
      // their bounds, so this is also what manylp's value-fixing
      // effectively does.
      double fixed_value;
      if (stage_status == operations_research::MPSolver::AT_LOWER_BOUND) {
        fixed_value = lower;
      } else if (stage_status == operations_research::MPSolver::AT_UPPER_BOUND) {
        fixed_value = upper;
      } else {
        continue;
      }
      variable->SetBounds(fixed_value, fixed_value);
    }

    // Stage 2: minimum total flux on the stage-1 optimal face.
    auto* objective = solver.MutableObjective();
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      objective->SetCoefficient(forward_variables[reaction_index], 1.0);
      if (reverse_variables[reaction_index]) {
        objective->SetCoefficient(reverse_variables[reaction_index], 1.0);
      }
    }
    objective->SetMinimization();

    const auto stage2_status = solver.Solve();
    if (stage2_status != operations_research::MPSolver::OPTIMAL) {
      if (!s_pfba_warned) {
        amrex::Print() << "pFBA stage-2 LP failed (status=" << stage2_status
                       << "); keeping the plain FBA solution" << std::endl;
        s_pfba_warned = true;
      }
      return;
    }

    // Stage-2 flux vector, restored if the tie-break stage fails.
    std::vector<double> pfba_fluxes(cache.reactions.size());
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      pfba_fluxes[reaction_index] = flux_variables[reaction_index]->solution_value();
    }

    // Stage-2 certificate data, used as the final-stage duals if the
    // tie-break stage below falls back. Read BEFORE the stage-2 fixing
    // pass: the first SetBounds desynchronizes the solver's solution
    // (same trap as the column snapshot below).
    solution.final_stage = 2;
    solution.objective_final = objective->Value();
    solution.param_reduced_cost_final.assign(s_param_indices.size(), 0.0);
    for (std::size_t j = 0; j < s_param_indices.size(); ++j) {
      solution.param_reduced_cost_final[j] =
        flux_variables[s_param_indices[j]]->reduced_cost();
    }

    // Stage-2 reduced-cost fixing: carve out the exact L1-optimal face.
    // Every column participates (originals and split parts), matching
    // manylp's fixing over all augmented columns.
    //
    // ALL statuses, duals and bounds are snapshotted first: the first
    // SetBounds invalidates the MPSolver's solution synchronization, and
    // any later basis_status()/reduced_cost() read returns garbage
    // (OR-Tools logs "The model has been changed since the solution was
    // last computed" and reports FREE/0 for every remaining column).
    // manylp has the same shape -- it reads col_dual/row_dual out of one
    // solution snapshot and only then calls changeColsBounds.
    struct LexColumn {
      operations_research::MPVariable* variable;
      operations_research::MPSolver::BasisStatus status;
      double reduced_cost;
      double lb;
      double ub;
    };
    std::vector<LexColumn> stage2_columns;
    stage2_columns.reserve(flux_variables.size() * 2);
    const auto snapshot_columns = [&stage2_columns](
      const std::vector<operations_research::MPVariable*>& columns) {
      for (auto* variable : columns) {
        if (variable == nullptr) {
          continue;
        }
        stage2_columns.push_back({variable, variable->basis_status(),
                                  variable->reduced_cost(), variable->lb(),
                                  variable->ub()});
      }
    };
    snapshot_columns(flux_variables);
    snapshot_columns(forward_variables);
    snapshot_columns(reverse_variables);
    for (const auto& column : stage2_columns) {
      if (!(std::abs(column.reduced_cost) > dual_tol)) {
        continue;
      }
      if (!(column.lb < column.ub)) {
        continue;
      }
      // Exact-bound fixing, as in the stage-1 transition above.
      double fixed_value;
      if (column.status == operations_research::MPSolver::AT_LOWER_BOUND) {
        fixed_value = column.lb;
      } else if (column.status == operations_research::MPSolver::AT_UPPER_BOUND) {
        fixed_value = column.ub;
      } else {
        continue;
      }
      column.variable->SetBounds(fixed_value, fixed_value);
    }

    // Stage 3: unique-vertex tie-break on the L1-optimal face. Weights are
    // drawn from a bit-exact splitmix64 stream in column-creation order
    // (originals, then every reaction's forward part, then its reverse
    // part), matching manylp's seeded random objective over all augmented
    // columns. The same solver instance is re-solved so glop warm-starts
    // from the stage-2 basis (manylp's primal-warm stage transition).
    objective->Clear();
    std::uint64_t weight_state = 0x424D5831ULL;  // "BMX1": arbitrary fixed seed
    for (const auto* variable : flux_variables) {
      objective->SetCoefficient(variable, splitmix64_weight(weight_state));
    }
    for (const auto* variable : forward_variables) {
      objective->SetCoefficient(variable, splitmix64_weight(weight_state));
    }
    for (const auto* variable : reverse_variables) {
      if (variable != nullptr) {
        objective->SetCoefficient(variable, splitmix64_weight(weight_state));
      }
    }
    objective->SetMinimization();

    const auto tiebreak_status = solver.Solve();
    if (tiebreak_status != operations_research::MPSolver::OPTIMAL) {
      if (!s_tiebreak_warned) {
        amrex::Print() << "lexicographic tie-break LP failed (status=" << tiebreak_status
                       << "); keeping the pFBA solution" << std::endl;
        s_tiebreak_warned = true;
      }
      solution.fluxes = std::move(pfba_fluxes);
    } else {
      for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
        solution.fluxes[reaction_index] = flux_variables[reaction_index]->solution_value();
      }
      // Stage-3 certificate data: the tie-break vertex is the returned
      // one, so its own objective value and param-column duals are the
      // final-stage certificate.
      solution.final_stage = 3;
      solution.objective_final = objective->Value();
      for (std::size_t j = 0; j < s_param_indices.size(); ++j) {
        solution.param_reduced_cost_final[j] =
          flux_variables[s_param_indices[j]]->reduced_cost();
      }
    }
    if (s_glucose_exchange_index >= 0) {
      solution.glucose_exchange = -solution.fluxes[s_glucose_exchange_index];
    }
    if (s_nh4_exchange_index >= 0) {
      solution.nh4_exchange = -solution.fluxes[s_nh4_exchange_index];
    }
  }

  // Solve the FBA LP with a subset of exchange variables' lower bounds
  // overridden (the coupled exchanges' effective bounds; every other
  // bound from the immutable SBML cache). Two wrappers below provide the
  // explicit (index, bound) signature used by the legacy/force-solve path
  // and the k-D uptake-vector signature used by the parametric atlas
  // (probe and validation solves); the variable-creation order in the LP
  // build is unchanged, so every LP is bit-identical to the pre-D2 build
  // for the same bounds.
  FbaSolution
  solve_lp_at_bounds(const std::vector<std::pair<int, double>>& overrides);

  // k-D variant: one override per active parametric exchange, bound
  // -u_j (u_j = the param's effective uptake limit, positive).
  FbaSolution
  solve_lp_at_bounds(const std::vector<double>& u)
  {
    std::vector<std::pair<int, double>> overrides;
    overrides.reserve(u.size());
    for (std::size_t j = 0; j < u.size() && j < s_param_indices.size(); ++j) {
      overrides.emplace_back(s_param_indices[j], -u[j]);
    }
    return solve_lp_at_bounds(overrides);
  }

  FbaSolution
  solve_lp_at_bounds(const std::vector<std::pair<int, double>>& overrides)
  {
    FbaSolution solution;

    operations_research::MPSolver solver(
      "bmx_fba_growth_lp",
      operations_research::MPSolver::GLOP_LINEAR_PROGRAMMING);

    const double infinity = solver.infinity();
    std::vector<operations_research::MPVariable*> flux_variables;
    flux_variables.reserve(cache.reactions.size());

    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      const auto& reaction = cache.reactions[reaction_index];
      double lower_bound = std::isfinite(reaction.lower_bound) ? reaction.lower_bound : -infinity;
      const double upper_bound = std::isfinite(reaction.upper_bound) ? reaction.upper_bound : infinity;

      for (const auto& bound_override : overrides) {
        if (static_cast<int>(reaction_index) == bound_override.first) {
          lower_bound = bound_override.second;
        }
      }

      flux_variables.push_back(solver.MakeNumVar(lower_bound, upper_bound, reaction.id));
    }

    for (std::size_t metabolite_index = 0; metabolite_index < cache.metabolite_ids.size(); ++metabolite_index) {
      auto* constraint = solver.MakeRowConstraint(0.0, 0.0, cache.metabolite_ids[metabolite_index]);
      for (const auto& term : cache.metabolite_terms[metabolite_index]) {
        constraint->SetCoefficient(flux_variables[term.first], term.second);
      }
    }

    auto* objective = solver.MutableObjective();
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      const double coefficient = cache.reactions[reaction_index].objective_coefficient;
      if (coefficient != 0.0) {
        objective->SetCoefficient(flux_variables[reaction_index], coefficient);
      }
    }

    if (cache.objective_is_maximize) {
      objective->SetMaximization();
    } else {
      objective->SetMinimization();
    }

    const auto status = solver.Solve();
    if (status != operations_research::MPSolver::OPTIMAL) {
      amrex::Print() << "FBA LP solve failed for model " << cache.model_path
                     << " status=" << status << std::endl;
      // A failed LP must not remove mass from the medium: report zero
      // growth and zero exchange. The warning above surfaces persistent
      // failures.
      return solution;
    }
    solution.optimal = true;

    solution.objective = objective->Value();
    solution.fluxes.reserve(cache.reactions.size());
    for (const auto* variable : flux_variables) {
      solution.fluxes.push_back(variable->solution_value());
    }

    // Stage-1 per-variable basis state for the lexicographic fixing
    // stages (see apply_lexicographic_canonicalization).
    solution.stage1_status.reserve(flux_variables.size());
    solution.stage1_reduced_cost.reserve(flux_variables.size());
    for (const auto* variable : flux_variables) {
      solution.stage1_status.push_back(static_cast<int>(variable->basis_status()));
      solution.stage1_reduced_cost.push_back(variable->reduced_cost());
    }

    // Final-stage certificate defaults: with plain FBA (or before the
    // canonicalization below advances the stage) the stage-1 solve IS the
    // final stage, so the stage-1 objective value and param-column duals
    // stand in. apply_lexicographic_canonicalization overwrites both on
    // every stage it completes.
    solution.final_stage = 1;
    solution.objective_final = solution.objective;
    solution.param_reduced_cost_final.reserve(s_param_indices.size());
    for (const int param_index : s_param_indices) {
      solution.param_reduced_cost_final.push_back(
        solution.stage1_reduced_cost[param_index]);
    }

    // Signed specific glucose exchange (mmol/gDW/hr): positive = net uptake
    // from the medium, negative = net secretion back into the medium. The
    // exchange reactions are written "met -->" so the LP flux sign is the
    // opposite of the medium-side convention. No zero-clamp here: glucose
    // secretion returns to the medium through the signed coupling. NH4+
    // (mesh slot 4) is extracted the same way.
    if (s_glucose_exchange_index >= 0) {
      solution.glucose_exchange = -solution.fluxes[s_glucose_exchange_index];
      solution.glucose_reduced_cost =
        flux_variables[s_glucose_exchange_index]->reduced_cost();
    }
    if (s_nh4_exchange_index >= 0) {
      solution.nh4_exchange = -solution.fluxes[s_nh4_exchange_index];
    }

    // Lexicographic canonicalization (pFBA + unique-vertex tie-break):
    // re-solve for the canonical flux distribution at the optimum (see
    // apply_lexicographic_canonicalization). Overwrites the stage-1
    // fluxes and the final-stage certificate data (objective and reduced
    // cost stay stage-1 in solution.objective/glucose_reduced_cost so
    // the biomass identity is unaffected); the exchange ledger below
    // sees the canonical fluxes.
    if (BMXChemistry::fba_pfba && s_objective_reaction_indices.size() == 1) {
      // The canonicalization LP must see the SAME coupled-exchange bounds
      // the stage-1 solve saw: every override is passed through (reactions
      // not overridden keep their native cached bounds -- the k=0 path
      // passes no overrides at all, so the LP sits at its native bounds).
      apply_lexicographic_canonicalization(overrides, solution);
    }

    solution.exchange_fluxes.assign(s_exchange_ids.size(), 0.0);
    for (std::size_t k = 0; k < s_exchange_indices.size(); ++k) {
      solution.exchange_fluxes[k] = solution.fluxes[s_exchange_indices[k]];
    }
    solution.exchange_nnz.clear();
    for (std::size_t k = 0; k < solution.exchange_fluxes.size(); ++k) {
      if (!(std::abs(solution.exchange_fluxes[k]) < 1.0e-12)) {
        solution.exchange_nnz.push_back(static_cast<int>(k));
      }
    }

    if (!std::isfinite(solution.objective) || !std::isfinite(solution.glucose_exchange) ||
        !std::isfinite(solution.nh4_exchange)) {
      amrex::Print() << "FBA LP returned non-finite values (mu=" << solution.objective
                     << " exchange=" << solution.glucose_exchange
                     << " nh4=" << solution.nh4_exchange << "); ignoring this solve"
                     << std::endl;
      return solution;
    }
    solution.finite = true;

    return solution;
  }

  // Per-call accounting after a fresh solve: exchange-flux ledger
  // accumulation, debug stdout (objective value + nonzero exchange flux
  // summary) and the per-particle tracking CSV row. Refactored verbatim
  // from compute_fba_growth's fresh-solve path; flux_by_id is built by the
  // caller, which also feeds the solve cache with it.
  void
  account_and_report(const FbaSolution& solution,
                     const std::unordered_map<std::string, double>& flux_by_id,
                     const ParticleInput& particle,
                     Real time, Real dt,
                     double glucose_uptake_limit)
  {
    // Exchange-flux ledger: accumulate this particle's mass-weighted moles
    // exchanged with the medium, per exchange reaction.
    accumulate_exchange_ledger(solution.exchange_fluxes, solution.exchange_nnz,
                               particle.volume, dt);

    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA objective value=" << solution.objective << std::endl;
      amrex::Print() << "FBA exchange flux summary:";
      bool printed_any_flux = false;
      for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
        const auto& reaction = cache.reactions[reaction_index];
        if (reaction.id.rfind("R_Ex_", 0) != 0 && reaction.id.rfind("EX_", 0) != 0) {
          continue;
        }

        const double flux_value = solution.fluxes[reaction_index];
        if (std::abs(flux_value) < 1.0e-12) {
          continue;
        }

        if (!printed_any_flux) {
          amrex::Print() << std::endl;
          printed_any_flux = true;
        }
        amrex::Print() << "  " << reaction.id << "=" << flux_value << std::endl;
      }
      if (!printed_any_flux) {
        amrex::Print() << " none" << std::endl;
      }
    }

    if (BMXChemistry::fba_debug) {
      append_fba_debug_row(time, particle.particle_id, particle.cell_type, particle.a_in, particle.a_out,
                           glucose_uptake_limit, solution.objective, solution.objective, flux_by_id);
    }
  }

  // One fresh LP solve plus per-call accounting: the legacy path (also
  // the cross-check and fallback modes). lp_bound_overrides carries the
  // coupled exchanges' effective bounds for this solve; ac_mode extends
  // the debug A/C check tag ("" on the legacy path).
  FbaResult
  solve_and_account(const ParticleInput& particle, Real time, Real dt,
                    double glucose_uptake_limit,
                    const std::vector<std::pair<int, double>>& lp_bound_overrides,
                    const char* ac_mode)
  {
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check" << ac_mode << " A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }

    FbaSolution solution = solve_lp_at_bounds(lp_bound_overrides);
    if (!solution.optimal || !solution.finite) {
      // A failed LP must not remove mass from the medium: report zero
      // growth and zero exchange. The helper's warnings surface failures.
      return {0.0, 0.0, 0.0};
    }

    std::unordered_map<std::string, double> flux_by_id;
    flux_by_id.reserve(cache.reactions.size());
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      flux_by_id.emplace(cache.reactions[reaction_index].id, solution.fluxes[reaction_index]);
    }
    account_and_report(solution, flux_by_id, particle, time, dt, glucose_uptake_limit);
    return {static_cast<Real>(solution.objective),
            static_cast<Real>(solution.glucose_exchange),
            static_cast<Real>(solution.nh4_exchange)};
  }

  // ---------------------------------------------------------------------
  // Bounds-parametric LP cache (manylp-style): certified k-D affine
  // regions over the active coupled exchange bounds. The LP family here
  // shares constraint matrix and objective; the only bounds that change
  // between calls are the active params' exchange lower bounds -u_j
  // (u_j = effective uptake limits, registry order = s_param_indices).
  //
  // Certificate (manylp's bound-only lemma, factorization-free): an
  // optimal basis stays dual feasible when only bounds change, so the
  // solution is affine in the bounds wherever it stays primal feasible.
  // Per region we store the affine solution map (anchor flux vector plus
  // chord slope columns from k axis probes, each through the full
  // canonical pipeline) and certify it at admission with the ANCHOR's
  // reduced costs: for every param j, the map's biomass-slope must equal
  // the stage-1 dual slope and the map's final-stage-objective slope must
  // equal the final stage's dual slope (both checks compare w + s
  // against zero: for every stage, d(objective*)/du_j == -s_j for the
  // MPSolver reduced cost s_j of a column whose lower bound is -u_j).
  // Wherever the map is primal feasible it then reproduces the
  // pipeline's answer -- membership is exact primal feasibility of the
  // map (own-bound rows for the moving param bounds, support rows for
  // the varying reactions, per-param domain box as a fast pre-filter).
  // Regions are built at init by seeding and extended at runtime after
  // repair solves; every certificate or validation failure falls back to
  // per-call solves (never wrong answers, only slower).
  // ---------------------------------------------------------------------
  struct FbaRegion
  {
    // Anchor (the solve the map is stored at) and its certified box per
    // active param: box_lo/box_hi form a conservative superset of the
    // exact membership region (banded inequality projections), used only
    // as a fast pre-filter -- the exact test is region_contains.
    std::vector<double> u_anchor;  // k
    std::vector<double> box_lo;    // k
    std::vector<double> box_hi;    // k
    // Affine map: v(u) = v_line + slopes*(u - u_anchor), row-major
    // [n x k], slopes[i*k + j] = d(v_i)/d(u_j).
    double obj_line = 0.0;   // biomass objective at the anchor (1/hr)
    double glc_line = 0.0;   // signed glucose exchange at the anchor (+ = uptake)
    double nh4_line = 0.0;   // signed NH4 exchange at the anchor (+ = uptake)
    double obj_final_line = 0.0;  // final-stage objective at the anchor
    int final_stage = 1;     // stage that produced v_line (1|2|3)
    std::vector<double> w_obj;   // k: d(objective)/d(u_j)
    std::vector<double> w_glc;   // k: d(glucose exchange)/d(u_j)
    std::vector<double> w_nh4;   // k: d(NH4 exchange)/d(u_j)
    // Dense flux vector at the anchor and slope columns, cache.reactions
    // order.
    std::vector<double> v_line;
    std::vector<double> slopes;  // n*k
    // Certificate duals at the anchor, s_param_indices order: stage-1
    // reduced costs (biomass identity) and final-stage reduced costs.
    std::vector<double> s_primary;  // k
    std::vector<double> s_final;    // k
    // Exact membership rows: ascending cache.reactions indices outside
    // the param set whose map value varies (max_j |slopes| > 1e-9).
    // Off-support reactions are constant, hence feasible wherever the
    // anchor is. Evaluated against the FIXED cache bounds; the k moving
    // own-bound rows are handled separately in region_contains.
    std::vector<int> support_rows;
    // Ledger support: ascending s_exchange_ids indices this region can
    // produce nonzero values for (anchor nnz union supp(slopes) on
    // exchanges). The accumulator's 1e-12 re-check reduces the anchor
    // path to exactly the anchor's own nonzero set.
    std::vector<int> ledger_nnz;
    // flux_by_id at the anchor (built once) so the anchor fast path
    // reproduces the former cached path's debug CSV bytes exactly.
    std::unordered_map<std::string, double> flux_by_id;
    // Bounded-pool bookkeeping (manylp: eviction = min(hits, last_used)).
    long hits = 0;
    long last_used = 0;
  };

  // Certified regions in build order (lookup = nearest anchor, then
  // first membership match in this order); read-only after init except
  // for extend_atlas (the call site is serial).
  std::vector<FbaRegion> s_regions;
  bool s_parametric_ok = false;
  // Known-infeasible uptake points. Feasibility is monotone in every u_j
  // (lowering any uptake bound only shrinks the feasible box), so the
  // feasible set is a down-set: anything componentwise <= a failed point
  // is infeasible too. We keep the non-dominated failed points; a query
  // dominated by any of them is condemned without a solve. (D1/D2's
  // scalar s_infeasible_below was the k == 1 single-point special case.)
  // The LP family is provably feasible for all u >= 0 (all-zero flux), so
  // in practice this list stays empty -- it is a safety net only.
  std::vector<std::vector<double>> s_infeasible_points;
  // Admission floor per param: repair-time region admission skips its
  // probe solves for any coordinate at or below its floor, where the
  // certificate is not attainable (GLOP reduced-cost dust at tiny u;
  // observed floor ~2e-4 for glucose). Repairs still solve and serve.
  std::vector<double> s_admission_floor;
  // Zero-dim store (k == 0): one anchor solve at the native bounds.
  FbaSolution s_zero_dim_solution;
  bool s_zero_dim_ok = false;
  std::unordered_map<std::string, double> s_zero_dim_flux_by_id;
  // Its exchange-ledger support (ascending s_exchange_ids indices with
  // |flux| >= 1e-12 at the anchor; the LP is constant for k == 0, so
  // this list is exact for the whole run).
  std::vector<int> s_zero_dim_ledger;
  // Diagnostics: monotone lookup counter (last_used stamps) and the
  // running count of coverage-miss repairs (logged per event; the run's
  // repair rate is the atlas-health tripwire).
  long s_atlas_clock = 0;
  long s_repair_count = 0;
  constexpr int kMaxFbaRegions = 256;

  // Ledger accumulation for the region paths: walk the region's ledger
  // support and read each flux through flux_at(k) (k indexes
  // s_exchange_ids), applying the same 1e-12 dust filter and mass
  // weighting as accumulate_exchange_ledger.
  template <typename FluxAt>
  void
  accumulate_exchange_ledger_fn(const std::vector<int>& ledger_nnz,
                                Real particle_volume, Real dt, FluxAt&& flux_at)
  {
    const double mass_gdw = particle_volume * BMXChemistry::fba_gdw_density;
    const double step_hours = dt / Real(3600.0);
    if (mass_gdw > 0.0) {
      for (const int k : ledger_nnz) {
        const double flux_value = flux_at(k);
        if (std::abs(flux_value) < 1.0e-12) {
          continue;
        }
        s_step_mol[k] += flux_value * 1.0e-3 * mass_gdw * step_hours;
      }
    }
  }

  // Core region construction. Two anchor forms: a solved FbaSolution
  // (seeding and repair admission -- its stage-1/final-stage param duals
  // feed the certificate) and raw anchor data (the repair-path pairing
  // fallback, whose anchor is an existing region's stored map). The
  // probes are k full-pipeline solves at u_a + delta_j*e_j. Returns
  // false when the certificate fails (an interior breakpoint between the
  // anchor and a probe, or a fallback stage whose vertex the map does
  // not reproduce); the region is then not installed and callers fall
  // back to per-call solves.
  bool
  build_region_core(const std::vector<double>& v_a, double obj_a, double glc_a,
                    double nh4_a, double obj_final_a,
                    const std::vector<double>& s_primary_a,
                    const std::vector<double>& s_final_a, int final_stage_a,
                    const std::vector<double>& u_a, const std::vector<double>& delta,
                    const std::vector<FbaSolution>& probes, FbaRegion& region);
  bool
  build_region_core(const FbaSolution& anchor, const std::vector<double>& u_a,
                    const std::vector<double>& delta,
                    const std::vector<FbaSolution>& probes, FbaRegion& region)
  {
    const std::size_t k = s_param_indices.size();
    if (anchor.param_reduced_cost_final.size() != k ||
        anchor.stage1_reduced_cost.size() < cache.reactions.size()) {
      return false;
    }
    std::vector<double> s_primary(k);
    for (std::size_t j = 0; j < k; ++j) {
      s_primary[j] = anchor.stage1_reduced_cost[s_param_indices[j]];
    }
    return build_region_core(anchor.fluxes, anchor.objective,
                             anchor.glucose_exchange, anchor.nh4_exchange,
                             anchor.objective_final,
                             s_primary, anchor.param_reduced_cost_final,
                             anchor.final_stage, u_a, delta, probes, region);
  }

  bool
  build_region_core(const std::vector<double>& v_a, double obj_a, double glc_a,
                    double nh4_a, double obj_final_a,
                    const std::vector<double>& s_primary_a,
                    const std::vector<double>& s_final_a, int final_stage_a,
                    const std::vector<double>& u_a, const std::vector<double>& delta,
                    const std::vector<FbaSolution>& probes, FbaRegion& region)
  {
    const std::size_t k = s_param_indices.size();
    const std::size_t n = cache.reactions.size();
    if (k == 0 || u_a.size() != k || delta.size() != k || probes.size() != k ||
        v_a.size() != n || s_primary_a.size() != k || s_final_a.size() != k) {
      return false;
    }
    for (std::size_t j = 0; j < k; ++j) {
      if (delta[j] == 0.0 || !std::isfinite(delta[j]) ||
          !probes[j].optimal || !probes[j].finite ||
          probes[j].fluxes.size() != n) {
        return false;
      }
    }

    region.u_anchor = u_a;
    region.obj_line = obj_a;
    region.glc_line = glc_a;
    region.nh4_line = nh4_a;
    region.obj_final_line = obj_final_a;
    region.final_stage = final_stage_a;
    region.s_primary = s_primary_a;
    region.s_final = s_final_a;
    region.v_line = v_a;
    region.slopes.assign(n * k, 0.0);
    region.w_obj.assign(k, 0.0);
    region.w_glc.assign(k, 0.0);
    region.w_nh4.assign(k, 0.0);
    for (std::size_t j = 0; j < k; ++j) {
      for (std::size_t i = 0; i < n; ++i) {
        region.slopes[i * k + j] = (probes[j].fluxes[i] - v_a[i]) / delta[j];
      }
      region.w_obj[j] = (probes[j].objective - obj_a) / delta[j];
      region.w_glc[j] = (probes[j].glucose_exchange - glc_a) / delta[j];
      region.w_nh4[j] = (probes[j].nh4_exchange - nh4_a) / delta[j];
    }

    // Certificate at the anchor (defect D3), both identities per param:
    // (1) biomass -- the map's mu slope must equal the stage-1 dual
    // slope (mu is what the mesh coupling consumes); (2) final stage --
    // the map's chord slope of the final-stage objective must equal the
    // final stage's dual slope (the returned vertex is the pipeline's
    // answer). A mismatch means an interior breakpoint between the
    // anchor and a probe; the region is not certified.
    for (std::size_t j = 0; j < k; ++j) {
      if (std::abs(region.w_obj[j] + s_primary_a[j]) >
          1.0e-6 * std::max(1.0, std::abs(region.w_obj[j]))) {
        return false;
      }
      if (final_stage_a >= 2) {
        const double w_final =
          (probes[j].objective_final - obj_final_a) / delta[j];
        if (std::abs(w_final + s_final_a[j]) >
            1.0e-6 * std::max(1.0, std::abs(w_final))) {
          return false;
        }
      }
    }

    // Certified u-box per param (defect D2 walk details): a conservative
    // superset of the exact k-D membership region -- every moving affine
    // row projected onto each param's axis, worst-cased over the other
    // params' full domain box, widened by the edge band, and clipped to
    // the domain [0, u0_j]. At k == 1 the worst-case term is an empty
    // sum and the projection reduces to the 1-D interval walk's
    // arithmetic. The box is only a fast pre-filter; the exact test is
    // region_contains below.
    std::vector<double> u0(k);
    for (std::size_t j = 0; j < k; ++j) {
      u0[j] = -cache.reactions[s_param_indices[j]].lower_bound;
    }
    std::vector<double> box_lo(k, 0.0);
    std::vector<double> box_hi(k, std::numeric_limits<double>::infinity());
    // Project one half-space sum_i coeffs[i]*(u_i - u_a[i]) <op>= rhs
    // (lower_side: >=, upper_side: <=) onto every axis. Constant rows
    // are anchor-feasible, hence always feasible; dust rows (max_j
    // |slopes| <= 1e-9 AND |anchor value| <= 1e-9) can only mispredict a
    // <=1e-9-scale flux by <=1e-9 -- same rationale as the 1-D dust-pair
    // skip, orders of magnitude below the ledger's 1e-12 reporting floor.
    const auto project_halfspace = [&](const double* coeffs, double rhs,
                                       bool lower_side) {
      for (std::size_t j = 0; j < k; ++j) {
        const double cj = coeffs[j];
        if (!(std::abs(cj) > 1.0e-12)) {
          // This axis cannot help satisfy the row; the exact membership
          // test still evaluates the row at u.
          continue;
        }
        double s_min = 0.0;
        double s_max = 0.0;
        for (std::size_t i = 0; i < k; ++i) {
          if (i == j) {
            continue;
          }
          const double lo = coeffs[i] * (0.0 - u_a[i]);
          const double hi = coeffs[i] * (u0[i] - u_a[i]);
          s_min += std::min(lo, hi);
          s_max += std::max(lo, hi);
        }
        // The direction that gives this row its best chance to hold is
        // set by the ROW (lower-side rows are easiest to satisfy when
        // the other terms are maximal, upper-side rows when minimal),
        // NOT by cj's sign; k == 1 makes both empty sums, which is why
        // the 1-D atlas was immune to picking the wrong one.
        const double s_ext = lower_side ? s_max : s_min;
        if ((lower_side && cj > 0.0) || (!lower_side && cj < 0.0)) {
          box_lo[j] = std::max(box_lo[j], u_a[j] + (rhs - s_ext) / cj);
        } else {
          box_hi[j] = std::min(box_hi[j], u_a[j] + (rhs - s_ext) / cj);
        }
      }
    };
    // Own-bound rows, ALWAYS (defect D1): each param's exchange variable
    // must respect its own moving lower bound -u_j (and its fixed upper
    // bound). Generalizes the 1-D glucose special case wc = w + 1 to a
    // half-space per param; these rows hold even when the variable's
    // slope is zero (basic/slack case).
    std::vector<double> own_coeffs(k);
    for (std::size_t j = 0; j < k; ++j) {
      const std::size_t own = s_param_indices[j];
      for (std::size_t i = 0; i < k; ++i) {
        own_coeffs[i] = region.slopes[own * k + i];
      }
      own_coeffs[j] += 1.0;  // d(v_own + u_j)/d(u_j)
      project_halfspace(own_coeffs.data(), -region.v_line[own] - u_a[j], true);
      const double upper = cache.reactions[own].upper_bound;
      if (std::isfinite(upper)) {
        project_halfspace(region.slopes.data() + own * k,
                          upper - region.v_line[own], false);
      }
    }
    // Support rows: every other reaction whose map value varies.
    for (std::size_t i = 0; i < n; ++i) {
      bool is_param = false;
      double max_abs_slope = 0.0;
      for (std::size_t j = 0; j < k; ++j) {
        if (static_cast<int>(i) == s_param_indices[j]) {
          is_param = true;
        }
        max_abs_slope = std::max(max_abs_slope,
                                 std::abs(region.slopes[i * k + j]));
      }
      if (is_param || !(max_abs_slope > 1.0e-9)) {
        continue;
      }
      const double li = cache.reactions[i].lower_bound;
      const double ui = cache.reactions[i].upper_bound;
      if (std::isfinite(li)) {
        project_halfspace(region.slopes.data() + i * k,
                          li - region.v_line[i], true);
      }
      if (std::isfinite(ui)) {
        project_halfspace(region.slopes.data() + i * k,
                          ui - region.v_line[i], false);
      }
    }

    // Edge band: widen by ~1e-9·max(1,|u|) to absorb projection rounding;
    // flux violations at the edges stay at numerical dust level. Then
    // clip to the runtime query domain [0, u0_j] (u_j is always
    // min(native bound, kinetic cap), never above the native bound).
    for (std::size_t j = 0; j < k; ++j) {
      const double band = 1.0e-9 * std::max(1.0, std::abs(u_a[j]));
      if (std::isfinite(box_lo[j])) {
        box_lo[j] -= band;
      }
      if (std::isfinite(box_hi[j])) {
        box_hi[j] += band;
      }
      box_lo[j] = std::max(box_lo[j], 0.0);
      if (std::isfinite(box_hi[j])) {
        box_hi[j] = std::min(box_hi[j], u0[j]);
      }
      if (!(box_lo[j] <= box_hi[j])) {
        return false;
      }
    }
    region.box_lo = std::move(box_lo);
    region.box_hi = std::move(box_hi);

    // Exact membership rows (ascending cache.reactions indices): every
    // non-param reaction whose map value varies. Off-support reactions
    // are constant, hence feasible wherever the anchor is.
    region.support_rows.clear();
    for (std::size_t i = 0; i < n; ++i) {
      bool is_param = false;
      double max_abs_slope = 0.0;
      for (std::size_t j = 0; j < k; ++j) {
        if (static_cast<int>(i) == s_param_indices[j]) {
          is_param = true;
        }
        max_abs_slope = std::max(max_abs_slope,
                                 std::abs(region.slopes[i * k + j]));
      }
      if (!is_param && max_abs_slope > 1.0e-9) {
        region.support_rows.push_back(static_cast<int>(i));
      }
    }

    // Ledger support: anchor's exchange nnz union supp(slopes) on
    // exchanges, ascending.
    region.ledger_nnz.clear();
    std::vector<int> anchor_nnz;
    std::vector<int> slope_supp;
    for (std::size_t e = 0; e < s_exchange_indices.size(); ++e) {
      const std::size_t reaction_index = s_exchange_indices[e];
      if (!(std::abs(v_a[reaction_index]) < 1.0e-12)) {
        anchor_nnz.push_back(static_cast<int>(e));
      }
      for (std::size_t j = 0; j < k; ++j) {
        if (region.slopes[reaction_index * k + j] != 0.0) {
          slope_supp.push_back(static_cast<int>(e));
          break;
        }
      }
    }
    region.ledger_nnz.reserve(anchor_nnz.size() + slope_supp.size());
    std::set_union(anchor_nnz.begin(), anchor_nnz.end(),
                   slope_supp.begin(), slope_supp.end(),
                   std::back_inserter(region.ledger_nnz));

    // Debug map at the anchor (exact stored values, including -0.0).
    region.flux_by_id.clear();
    region.flux_by_id.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      region.flux_by_id.emplace(cache.reactions[i].id, region.v_line[i]);
    }

    return true;
  }

  // Exact membership (defect D15, manylp's policy): per-param box fast
  // reject, then the k own-bound rows (each param's exchange value on
  // its MOVING lower bound -u_j and fixed upper bound), then the support
  // rows (varying reactions against their fixed bounds). Off-support
  // reactions are constant, hence feasible wherever the anchor is.
  bool
  region_contains(const FbaRegion& region, const std::vector<double>& u)
  {
    const std::size_t k = s_param_indices.size();
    if (u.size() != k || region.u_anchor.size() != k) {
      return false;
    }
    for (std::size_t j = 0; j < k; ++j) {
      if (!(u[j] >= region.box_lo[j] && u[j] <= region.box_hi[j])) {
        return false;
      }
    }
    for (std::size_t j = 0; j < k; ++j) {
      const std::size_t own = s_param_indices[j];
      double v_own = region.v_line[own];
      double own_scale = 1.0 + std::abs(region.v_line[own]);
      for (std::size_t i = 0; i < k; ++i) {
        const double t_i = u[i] - region.u_anchor[i];
        v_own += t_i * region.slopes[own * k + i];
        own_scale += std::abs(t_i * region.slopes[own * k + i]);
      }
      // Dust tolerance: the row arithmetic carries ~1e-16-scale rounding
      // (|t| up to u0, |s| up to O(10) -> ~1e-14 absolute), which must
      // not reject a u the banded box already certified (observed:
      // v_own + u_j = -4e-16 at u = 9.6e-5 with the exact test).
      // Dust-scale violations sit ~1000x below the ledger's 1e-12
      // reporting floor; genuine mispredictions are O(1)-scale.
      const double own_tol = 1.0e-12 * own_scale;
      if (!(v_own >= -u[j] - own_tol)) {
        return false;
      }
      const double upper = cache.reactions[own].upper_bound;
      if (std::isfinite(upper) && !(v_own <= upper + own_tol)) {
        return false;
      }
    }
    for (const int row : region.support_rows) {
      double v = region.v_line[row];
      double row_scale = 1.0 + std::abs(region.v_line[row]);
      for (std::size_t j = 0; j < k; ++j) {
        const double t_j = u[j] - region.u_anchor[j];
        v += t_j * region.slopes[row * k + j];
        row_scale += std::abs(t_j * region.slopes[row * k + j]);
      }
      const double row_tol = 1.0e-12 * row_scale;
      if (v < cache.reactions[row].lower_bound - row_tol ||
          v > cache.reactions[row].upper_bound + row_tol) {
        return false;
      }
    }
    return true;
  }

  // Insert a region in build order; skips an exact duplicate (same
  // anchor AND same box -- the repair path can repropose an identical
  // region for a repeated miss, but the pairing fallback legitimately
  // reuses the nearest region's anchor with a WIDER box, which must be
  // admitted). No containment merging: first membership match wins.
  // Enforces the bounded pool with manylp's eviction (evict the region
  // with the fewest hits, ties broken by oldest use).
  void
  add_region(FbaRegion&& region)
  {
    for (const auto& existing : s_regions) {
      if (existing.u_anchor == region.u_anchor &&
          existing.box_lo == region.box_lo &&
          existing.box_hi == region.box_hi) {
        return;
      }
    }
    if (s_regions.size() >= static_cast<std::size_t>(kMaxFbaRegions)) {
      const auto victim = std::min_element(
        s_regions.begin(), s_regions.end(),
        [](const FbaRegion& a, const FbaRegion& b) {
          if (a.hits != b.hits) {
            return a.hits < b.hits;
          }
          return a.last_used < b.last_used;
        });
      amrex::Print() << "FBA parametric atlas full (" << kMaxFbaRegions
                     << " regions); evicting the least-used region"
                     << std::endl;
      s_regions.erase(victim);
    }
    s_regions.push_back(std::move(region));
  }

  // Region lookup (defect D15): try the region whose anchor is closest
  // to u first (L2 distance on the param vector, normalized by each
  // param's native bound), then a full scan in build order; the first
  // membership match wins. Stamps hits/last_used for the eviction
  // policy. Exact anchor hits fall out naturally: u == u_anchor always
  // satisfies the rows.
  const FbaRegion*
  find_region(const std::vector<double>& u)
  {
    ++s_atlas_clock;
    const std::size_t k = s_param_indices.size();
    if (u.size() != k || k == 0) {
      return nullptr;
    }
    const FbaRegion* nearest = nullptr;
    double best = std::numeric_limits<double>::infinity();
    for (const auto& region : s_regions) {
      double d2 = 0.0;
      for (std::size_t j = 0; j < k; ++j) {
        const double native = -cache.reactions[s_param_indices[j]].lower_bound;
        const double scaled = (u[j] - region.u_anchor[j]) / native;
        d2 += scaled * scaled;
      }
      if (d2 < best) {
        best = d2;
        nearest = &region;
      }
    }
    if (nearest != nullptr && region_contains(*nearest, u)) {
      // Stamp through the non-const vector (nearest itself is const*).
      const auto idx =
        static_cast<std::size_t>(nearest - s_regions.data());
      ++s_regions[idx].hits;
      s_regions[idx].last_used = s_atlas_clock;
      return &s_regions[idx];
    }
    for (const auto& region : s_regions) {
      if (region_contains(region, u)) {
        ++s_regions[static_cast<std::size_t>(&region - s_regions.data())].hits;
        s_regions[static_cast<std::size_t>(&region - s_regions.data())].last_used =
          s_atlas_clock;
        return &region;
      }
    }
    return nullptr;
  }

  // Diagonal validation (defect D17): a fresh canonical solve at the
  // region's diagonal point u0 + 0.5*delta must agree with the affine
  // map on mu and the signed glucose exchange -- the two values the mesh
  // coupling consumes. Hard tolerance: 1e-9 relative, floored at 1e-8
  // absolute. The floor exists because fresh GLOP solves overshoot the
  // true optimum by up to ~4.5e-9 at tiny u (tolerance-abuse noise,
  // quantified against HiGHS 1e-9/1e-10 in the D1 gate-2 investigation:
  // the parametric map is the accurate side there, so a pure 1e-9
  // relative test would reject every small-mu region on REFERENCE noise,
  // not map error; genuine slope bugs produce O(mu)-scale deviations far
  // above the floor). Deviations over the rest of the ledger support are
  // logged as information (alternative optima on the free exchanges).
  bool
  validate_region(const FbaRegion& region, const std::vector<double>& delta)
  {
    const std::size_t k = s_param_indices.size();
    std::vector<double> u_val(k);
    for (std::size_t j = 0; j < k; ++j) {
      u_val[j] = region.u_anchor[j] + 0.5 * delta[j];
    }
    const FbaSolution fresh = solve_lp_at_bounds(u_val);
    if (!fresh.optimal || !fresh.finite) {
      return false;
    }
    std::vector<double> t(k);
    double mu_affine = region.obj_line;
    double glc_affine = region.glc_line;
    for (std::size_t j = 0; j < k; ++j) {
      t[j] = u_val[j] - region.u_anchor[j];
      mu_affine += t[j] * region.w_obj[j];
      glc_affine += t[j] * region.w_glc[j];
    }
    const bool mu_ok =
      std::abs(mu_affine - fresh.objective) <=
      std::max(1.0e-9 * std::max(1.0, std::abs(fresh.objective)), 1.0e-8);
    const bool glc_ok =
      std::abs(glc_affine - fresh.glucose_exchange) <=
      1.0e-9 * std::max(1.0, std::abs(fresh.glucose_exchange));
    bool ok = mu_ok && glc_ok;
    double max_dev = 0.0;
    std::string max_dev_id;
    for (const int e : region.ledger_nnz) {
      const std::size_t r = s_exchange_indices[e];
      double affine_e = region.v_line[r];
      for (std::size_t j = 0; j < k; ++j) {
        affine_e += t[j] * region.slopes[r * k + j];
      }
      const double dev = std::abs(affine_e - fresh.fluxes[r]);
      if (dev > max_dev) {
        max_dev = dev;
        max_dev_id = s_exchange_ids[e];
      }
    }
    amrex::Print() << "FBA parametric region validation at u=[";
    for (std::size_t j = 0; j < k; ++j) {
      amrex::Print() << (j ? ", " : "") << u_val[j];
    }
    amrex::Print() << "]: " << (ok ? "PASS" : "FAIL")
                   << " (max exchange dev " << max_dev;
    if (!max_dev_id.empty()) {
      amrex::Print() << " on " << max_dev_id;
    }
    amrex::Print() << ")" << std::endl;
    return ok;
  }

  // Standard admission path: k axis probes from an anchor solution, each
  // through the full canonical pipeline, then build + validate.
  bool
  admit_region(const FbaSolution& anchor_solution,
               const std::vector<double>& u_anchor,
               const std::vector<double>& delta, FbaRegion& region)
  {
    const std::size_t k = s_param_indices.size();
    std::vector<FbaSolution> probes;
    probes.reserve(k);
    for (std::size_t j = 0; j < k; ++j) {
      std::vector<double> u_probe = u_anchor;
      u_probe[j] += delta[j];
      probes.push_back(solve_lp_at_bounds(u_probe));
      if (!probes.back().optimal || !probes.back().finite) {
        return false;
      }
    }
    if (!build_region_core(anchor_solution, u_anchor, delta, probes, region)) {
      return false;
    }
    return validate_region(region, delta);
  }

  // Runtime atlas extension after a repair solve (defect D11): admit the
  // fresh solve as a NEW anchor -- k axis probes from it (half-way
  // toward zero), each through the full canonical pipeline, then the
  // standard build+validate+insert path (k+1 canonical solves including
  // the repair solve itself). On certificate or validation failure,
  // fall back to pairing the fresh solve with the nearest existing
  // region's anchor (the 1-D extend_atlas pattern; k == 1 only, where a
  // two-point chord spans the single axis). Quietly does nothing when
  // admission is not certifiable -- the fresh solve already served this
  // call. Admission probes are skipped for any coordinate at or below
  // its s_admission_floor (the certificate is not attainable there --
  // GLOP reduced-cost dust at tiny u, observed floor ~2e-4 for glucose);
  // the free pairing fallback still runs.
  void
  extend_atlas(const FbaSolution& solution, const std::vector<double>& u)
  {
    if (!s_parametric_ok || s_regions.size() >= static_cast<std::size_t>(kMaxFbaRegions)) {
      return;
    }
    const std::size_t k = s_param_indices.size();
    if (k == 0 || u.size() != k ||
        solution.param_reduced_cost_final.size() != k) {
      return;
    }

    bool below_floor = false;
    for (std::size_t j = 0; j < k; ++j) {
      if (u[j] <= s_admission_floor[j]) {
        below_floor = true;
      }
    }
    if (!below_floor) {
      std::vector<double> delta(k);
      for (std::size_t j = 0; j < k; ++j) {
        delta[j] = -0.5 * u[j];  // probe half-way toward zero
      }
      FbaRegion region;
      if (admit_region(solution, u, delta, region)) {
        add_region(std::move(region));
        return;
      }
      for (std::size_t j = 0; j < k; ++j) {
        s_admission_floor[j] = std::max(s_admission_floor[j], u[j]);
      }
      amrex::Print() << "FBA parametric: region admission not certifiable at"
                        " u=" << u[0] << "; skipping admission probes at or"
                        " below this uptake (repairs still solve)" << std::endl;
    }

    // Pairing fallback with the nearest existing region's anchor. Only
    // k == 1: in k-D a two-point chord does not span the remaining axes.
    if (k != 1 || s_regions.empty()) {
      return;
    }
    const FbaRegion* nearest = nullptr;
    double best = std::numeric_limits<double>::infinity();
    for (const auto& region : s_regions) {
      const double dist = std::abs(u[0] - region.u_anchor[0]);
      if (dist < best) {
        best = dist;
        nearest = &region;
      }
    }
    if (nearest == nullptr || best == 0.0) {
      return;
    }
    FbaRegion region;
    if (!build_region_core(nearest->v_line, nearest->obj_line,
                           nearest->glc_line, nearest->nh4_line,
                           nearest->obj_final_line,
                           nearest->s_primary, nearest->s_final,
                           nearest->final_stage, nearest->u_anchor,
                           {u[0] - nearest->u_anchor[0]}, {solution}, region) ||
        !validate_region(region, {u[0] - nearest->u_anchor[0]})) {
      return;
    }
    add_region(std::move(region));
  }

  // The active parametric dimensions, in registry order: coupled
  // exchanges whose uptake law is not "none". D2 couples glucose only;
  // D3 appends NH4 (mesh slot 4). Zero active dims is a valid state
  // (defect D9): the atlas degenerates to the stored anchor solve.
  void
  rebuild_param_registry()
  {
    s_param_indices.clear();
    if (s_glucose_exchange_index >= 0 && !BMXChemistry::fba_uptake_none) {
      s_param_indices.push_back(s_glucose_exchange_index);
    }
    if (s_nh4_exchange_index >= 0 && !BMXChemistry::fba_nh4_uptake_none) {
      s_param_indices.push_back(s_nh4_exchange_index);
    }
  }

  // Init-time atlas seeding over the ACTIVE params only (defects
  // D10/D14). k == 0 (every coupled law "none"): one anchor solve at the
  // native bounds serves every call verbatim -- no atlas, no probes.
  // k == 1 (production default): probe the LP at the native glucose
  // uptake bound and half of it, certify a region, validate it at the
  // diagonal point against a fresh solve, then extend coverage toward
  // u = 0 by halving. k >= 2: a product grid {u0, u0/2, u0/4, u0/8}^k of
  // anchors, each admitted with axis probes (exercised from D3 on).
  // Any failure leaves s_parametric_ok = false (per-call solves, the
  // pre-parametric behavior), never wrong answers. Runs again on
  // restart (initialize_from_sbml re-entry): state is cleared first, so
  // the rebuild is idempotent.
  void
  build_parametric_regions()
  {
    s_regions.clear();
    s_parametric_ok = false;
    s_infeasible_points.clear();
    s_admission_floor.clear();
    s_zero_dim_ok = false;
    s_zero_dim_flux_by_id.clear();
    s_repair_count = 0;
    s_atlas_clock = 0;

    if (!BMXChemistry::fba_parametric) {
      return;
    }
    rebuild_param_registry();
    const std::size_t k = s_param_indices.size();

    if (k == 0) {
      // Zero active dims: the LP is constant (every coupled bound sits
      // at its native value), so the single stored anchor solve serves
      // every call verbatim -- the pre-parametric bound-keyed cache
      // behavior, bit-identical to the 1-D anchor path it replaces.
      s_zero_dim_solution = solve_lp_at_bounds(
        std::vector<std::pair<int, double>>{});
      if (!s_zero_dim_solution.optimal || !s_zero_dim_solution.finite) {
        amrex::Print() << "FBA parametric cache disabled: anchor solve at "
                          "the native bounds failed" << std::endl;
        return;
      }
      s_zero_dim_flux_by_id.reserve(cache.reactions.size());
      for (std::size_t i = 0; i < cache.reactions.size(); ++i) {
        s_zero_dim_flux_by_id.emplace(cache.reactions[i].id,
                                      s_zero_dim_solution.fluxes[i]);
      }
      s_zero_dim_ledger.clear();
      for (std::size_t e = 0; e < s_exchange_ids.size(); ++e) {
        if (std::abs(s_zero_dim_solution.fluxes[s_exchange_indices[e]]) >=
            1.0e-12) {
          s_zero_dim_ledger.push_back(static_cast<int>(e));
        }
      }
      s_zero_dim_ok = true;
      s_parametric_ok = true;
      amrex::Print() << "FBA parametric: no active uptake laws (k=0); a"
                        " single anchor solve serves all calls" << std::endl;
      return;
    }

    std::vector<double> u0(k);
    for (std::size_t j = 0; j < k; ++j) {
      u0[j] = -cache.reactions[s_param_indices[j]].lower_bound;
      if (!std::isfinite(u0[j]) || u0[j] <= 0.0) {
        amrex::Print() << "FBA parametric cache disabled: non-positive or "
                          "non-finite native uptake bound " << u0[j]
                       << " for param " << j << std::endl;
        return;
      }
    }
    s_admission_floor.assign(k, -std::numeric_limits<double>::infinity());

    const FbaSolution solution_a = solve_lp_at_bounds(u0);
    if (!solution_a.optimal || !solution_a.finite) {
      amrex::Print() << "FBA parametric cache disabled: anchor solve at the "
                        "native bounds (u0=" << u0[0] << ") failed" << std::endl;
      return;
    }

    if (k == 1) {
      // Production default (glucose only): D1's exact halving loop,
      // generalized to the k-D admission machinery. The first region
      // pairs the u0 anchor with a probe at u0/2; it must build AND
      // validate, else the atlas is disabled entirely (all-or-nothing,
      // as in D1).
      const double u0_1 = u0[0];
      const std::vector<double> u_half = {0.5 * u0_1};
      const FbaSolution solution_b = solve_lp_at_bounds(u_half);
      if (!solution_b.optimal || !solution_b.finite) {
        amrex::Print() << "FBA parametric cache disabled: probe solve at u="
                       << u_half[0] << " failed" << std::endl;
        return;
      }

      const std::vector<double> delta_first = {u_half[0] - u0_1};
      FbaRegion region;
      if (!build_region_core(solution_a, u0, delta_first, {solution_b},
                             region) ||
          !validate_region(region, delta_first)) {
        amrex::Print() << "FBA parametric cache disabled: certificate or "
                          "validation failed between u=" << u_half[0]
                       << " and u=" << u0_1 << std::endl;
        s_regions.clear();
        return;
      }
      add_region(std::move(region));

      // Extend coverage toward u = 0 by halving from the covered floor,
      // tiling the box with one region per probe. Each fresh probe is
      // paired with the PREVIOUS probe rather than the u0 anchor: chords
      // between distant anchors leave the bound box immediately outside
      // their own anchor pair, so adjacent probes are used -- for any two
      // optimal anchors the value function is concave in u and equals the
      // secant at both ends while staying below the dual line everywhere,
      // so z(u) = secant(u) across the whole segment; the box walk may
      // widen it further where the line stays feasible. Two clipping
      // mechanisms make one-region coverage unreachable here (verified by
      // instrumentation): with pFBA off, the +-1000 pseudo-bounds let the
      // LP park ~1000-magnitude degenerate loop fluxes on different
      // internal reactions at different u (e.g. one reaction carries
      // v=998.7 at u0 and v=0 at u0/2); with pFBA on the loops are gone
      // (the L1 norm exactly halves with u) but the L1-optimal face is
      // flat along the free exchanges (H2O/O2 can be rerouted through
      // L1-neutral cycles), so the canonical fluxes still switch between
      // alternative optima at different u and a chord is only feasible
      // across its own segment. The tiling is the certified
      // representation of that piecewise map. Halving reaches a noise
      // floor near u0/2^13 where GLOP reduced-cost dust breaks the
      // certificate; below that, runtime repair solves take over (cost
      // parity with per-call solving).
      int probes = 0;
      FbaSolution solution_prev = solution_b;
      std::vector<double> u_prev = u_half;
      while (probes < 16) {
        double floor_covered = std::numeric_limits<double>::infinity();
        for (const auto& r : s_regions) {
          floor_covered = std::min(floor_covered, r.box_lo[0]);
        }
        if (!std::isfinite(floor_covered) ||
            floor_covered <= 1.0e-12 * u0_1) {
          break;
        }
        const std::vector<double> u_next = {0.5 * floor_covered};
        FbaSolution solution_c = solve_lp_at_bounds(u_next);
        if (!solution_c.optimal || !solution_c.finite) {
          amrex::Print() << "FBA parametric: probe solve at u=" << u_next[0]
                         << " failed; coverage stops at u=" << floor_covered
                         << std::endl;
          break;
        }
        FbaRegion extra;
        const std::vector<double> delta_next = {u_next[0] - u_prev[0]};
        bool built =
          build_region_core(solution_prev, u_prev, delta_next,
                            {solution_c}, extra) &&
          validate_region(extra, delta_next);
        if (!built) {
          // Fall back to the u0 anchor: its chord is far wider, so the
          // secant slope is far less noise-amplified at tiny u (GLOP
          // reduced-cost dust grows as the objective shrinks).
          const std::vector<double> delta_wide = {u_next[0] - u0_1};
          built = build_region_core(solution_a, u0, delta_wide, {solution_c},
                                    extra) &&
                  validate_region(extra, delta_wide);
        }
        if (!built) {
          amrex::Print() << "FBA parametric: certificate failed below u="
                         << floor_covered << "; coverage stops there"
                         << std::endl;
          break;
        }
        add_region(std::move(extra));
        solution_prev = std::move(solution_c);
        u_prev = u_next;
        ++probes;
      }
    } else {
      // k >= 2 (exercised from D3 on): product grid over the active
      // params at {u0, u0/2, u0/4, u0/8}^k (manylp-style coverage
      // seeding; repairs fill the gaps). Each anchor is admitted through
      // the standard path with axis probes at half its own value. A
      // failed anchor is skipped (its cell goes to repair solves); the
      // atlas enables only if at least one region certifies.
      const double grid_frac[4] = {1.0, 0.5, 0.25, 0.125};
      const int n_grid = 4;
      long total_anchors = 1;
      for (std::size_t j = 0; j < k; ++j) {
        total_anchors *= n_grid;
      }
      std::vector<std::size_t> odom(k, 0);
      long anchors_tried = 0;
      long regions_built = 0;
      while (anchors_tried < total_anchors) {
        std::vector<double> u_vec(k);
        for (std::size_t j = 0; j < k; ++j) {
          u_vec[j] = grid_frac[odom[j]] * u0[j];
        }
        ++anchors_tried;
        const FbaSolution anchor = solve_lp_at_bounds(u_vec);
        if (anchor.optimal && anchor.finite) {
          std::vector<double> delta(k);
          for (std::size_t j = 0; j < k; ++j) {
            delta[j] = -0.5 * u_vec[j];
          }
          FbaRegion region;
          if (admit_region(anchor, u_vec, delta, region)) {
            add_region(std::move(region));
            ++regions_built;
          }
        }
        // Odometer increment (last index fastest).
        std::size_t j = k;
        while (j > 0) {
          --j;
          if (++odom[j] < static_cast<std::size_t>(n_grid)) {
            break;
          }
          odom[j] = 0;
        }
      }
      if (regions_built == 0) {
        amrex::Print() << "FBA parametric: no grid anchor certified (k=" << k
                       << "); falling back to per-call LP solves" << std::endl;
        return;
      }
    }

    s_parametric_ok = true;
    amrex::Print() << "FBA parametric atlas: " << s_regions.size()
                   << " region(s), k=" << k << std::endl;
    for (const auto& r : s_regions) {
      amrex::Print() << "  u0=[";
      for (std::size_t j = 0; j < k; ++j) {
        amrex::Print() << (j ? ", " : "") << r.u_anchor[j];
      }
      amrex::Print() << "] box=[";
      for (std::size_t j = 0; j < k; ++j) {
        amrex::Print() << (j ? ", " : "") << "[" << r.box_lo[j] << ", "
                       << r.box_hi[j] << "]";
      }
      amrex::Print() << "] w_obj=[";
      for (std::size_t j = 0; j < k; ++j) {
        amrex::Print() << (j ? ", " : "") << r.w_obj[j];
      }
      amrex::Print() << "] s_primary=[";
      for (std::size_t j = 0; j < k; ++j) {
        amrex::Print() << (j ? ", " : "") << r.s_primary[j];
      }
      amrex::Print() << "] final_stage=" << r.final_stage
                     << " ledger_support=" << r.ledger_nnz.size()
                     << " (supp(s)=" << r.support_rows.size() << ")"
                     << std::endl;
    }
  }
#endif
}

void
initialize_from_sbml(const std::string& sbml_file)
{
#ifdef AMREX_USE_OMP
  // The FBA exchange ledger and the parametric region state are
  // process-global and the compute_fba_growth call site is serial; an
  // OpenMP build would race them.
  amrex::Abort("use_fba_growth=1 requires a non-OpenMP build (BMX_OMP=OFF): "
               "the FBA ledger and parametric region state are not thread-safe");
#endif
  cache.model_path = sbml_file;

  if (cache.model_path.empty()) {
    amrex::Abort("chem_species.fba_sbml_file must be set when use_fba_growth is enabled");
  }

#ifdef BMX_USE_LIBSBML
  parse_sbml_metadata(cache.model_path);

  SBMLReader reader;
  SBMLDocument* document = reader.readSBMLFromFile(cache.model_path);
  if (!document) {
    amrex::Abort("Failed to create an SBML document from " + cache.model_path);
  }

  const auto* error_log = document->getErrorLog();
  const bool has_error_or_fatal = error_log &&
    (error_log->getNumFailsWithSeverity(LIBSBML_SEV_ERROR) > 0 ||
     error_log->getNumFailsWithSeverity(LIBSBML_SEV_FATAL) > 0);
  if (has_error_or_fatal) {
    document->printErrors();
    delete document;
    amrex::Abort("SBML document contains errors: " + cache.model_path);
  }

  if (document->getNumErrors() > 0) {
    document->printErrors();
  }

  if (document->getModel() == nullptr) {
    delete document;
    amrex::Abort("SBML document has no model: " + cache.model_path);
  }

  load_cache_from_model(document->getModel());
  build_exchange_index();

  // Optional input override of the glucose exchange uptake bound; applied
  // to the cached model before anything reads it, so the LP variable, the
  // solve-cache key and the bound report all see the same value.
  if (BMXChemistry::fba_glucose_uptake_bound >= 0.0) {
    if (s_glucose_exchange_index < 0) {
      amrex::Abort("chem_species.fba_glucose_uptake_bound set but the model has no mesh-coupled glucose exchange reaction");
    }
    cache.reactions[s_glucose_exchange_index].lower_bound =
      -static_cast<double>(BMXChemistry::fba_glucose_uptake_bound);
    amrex::Print() << "FBA glucose uptake bound overridden to "
                   << BMXChemistry::fba_glucose_uptake_bound
                   << " mmol/gDW/hr" << std::endl;
  }

  if (BMXChemistry::fba_nh4_uptake_bound >= 0.0) {
    if (s_nh4_exchange_index < 0) {
      amrex::Abort("chem_species.fba_nh4_uptake_bound set but the model has no mesh-coupled NH4 exchange reaction");
    }
    cache.reactions[s_nh4_exchange_index].lower_bound =
      -static_cast<double>(BMXChemistry::fba_nh4_uptake_bound);
    amrex::Print() << "FBA NH4 uptake bound overridden to "
                   << BMXChemistry::fba_nh4_uptake_bound
                   << " mmol/gDW/hr" << std::endl;
  }

  print_exchange_bounds();

#ifdef BMX_USE_ORTOOLS
  (void)run_ortools_smoke_test();
  build_parametric_regions();
#endif

  amrex::Print() << "Loaded FBA SBML model: " << cache.model_path << std::endl;
  delete document;
#else
  amrex::Abort("BMX was built without libSBML support but an SBML file was requested");
#endif
}

const std::string&
sbml_model_path()
{
  return cache.model_path;
}

FbaResult
compute_fba_growth(const ParticleInput& particle, Real time, Real dt)
{
#ifndef BMX_USE_LIBSBML
  return {0.0, 0.0, 0.0};
#else
  if (!cache.ready) {
    amrex::Abort("FBA model cache is not initialized");
  }

  // Only fungi run FBA. Bacteria/yeast growth is driven by the ABC network
  // (kbv path in the chemistry kernel), so solving their LP would be wasted
  // work; their exchange with the medium goes through the k6/k7/k4 terms.
  // To add FBA-driven cell types later, route by particle.cell_type here and
  // extend mesh_exchange_map accordingly.
  if (particle.cell_type != cellType::FUNGI) {
    return {0.0, 0.0, 0.0};
  }

#ifdef BMX_USE_ORTOOLS
  // -------------------------------------------------------------------
  // Bounds-parametric LP cache (manylp-style; see the FbaRegion notes).
  // The LP's only mesh-dependent inputs are the coupled exchanges'
  // lower bounds (D2: glucose; D3 adds NH4); every other bound, the
  // stoichiometry and the objective come from the immutable SBML cache.
  // The effective uptake-limit vector u (D2: the single glucose value)
  // is looked up in the certified region atlas built at init:
  //   - k = 0 active laws -> the stored anchor solve, verbatim,
  //   - exact anchor hit  -> stored solve values, no arithmetic,
  //   - inside a region   -> affine evaluation v(u) = v_line + S*t,
  //   - outside           -> one real solve + atlas extension (repair).
  // chem_species.fba_parametric = 0 or fba_force_solve = 1 bypasses the
  // atlas and solves on every call (legacy / cross-check behavior).
  // -------------------------------------------------------------------
  const double glucose_cap = BMXChemistry::fba_uptake_none
    ? 0.0
    : specific_flux_cap_from_concentration(particle.a_out, particle.area,
                                           particle.volume,
                                           CoupledMetabolite::glucose);
  const double nh4_cap = BMXChemistry::fba_nh4_uptake_none
    ? 0.0
    : specific_flux_cap_from_concentration(particle.n_out, particle.area,
                                           particle.volume,
                                           CoupledMetabolite::nh4);
  // Effective glucose uptake limit applied this solve (mmol/gDW/hr); used
  // as the cache key and for the debug CSV's uptake_limit column. With the
  // kinetic law it is min(native bound, kinetic cap); with law = none it
  // is the native bound. Identical to -max(lower_bound, -cap) as applied
  // to the LP variable below.
  double glucose_uptake_limit = 0.0;
  bool glucose_limit_known = false;
  if (s_glucose_exchange_index >= 0 &&
      std::isfinite(cache.reactions[s_glucose_exchange_index].lower_bound)) {
    glucose_uptake_limit = -cache.reactions[s_glucose_exchange_index].lower_bound;
    if (!BMXChemistry::fba_uptake_none) {
      glucose_uptake_limit = std::min(glucose_uptake_limit, glucose_cap);
    }
    glucose_limit_known = true;
  }

  // Effective NH4+ uptake limit (mirrors the glucose block; linear law
  // only, evaluated at the local mesh NH4 concentration n_out).
  double nh4_uptake_limit = 0.0;
  bool nh4_limit_known = false;
  if (s_nh4_exchange_index >= 0 &&
      std::isfinite(cache.reactions[s_nh4_exchange_index].lower_bound)) {
    nh4_uptake_limit = -cache.reactions[s_nh4_exchange_index].lower_bound;
    if (!BMXChemistry::fba_nh4_uptake_none) {
      nh4_uptake_limit = std::min(nh4_uptake_limit, nh4_cap);
    }
    nh4_limit_known = true;
  }

  // LP bound overrides for this solve: every coupled exchange with a known
  // effective limit. An override equal to the native bound (law = none, or
  // the no-finite-native-bound pass-through) is a no-op, so the LP handed
  // to the solver is bit-identical to the pre-D3 single-glucose build.
  std::vector<std::pair<int, double>> lp_bound_overrides;
  lp_bound_overrides.reserve(2);
  if (glucose_limit_known) {
    lp_bound_overrides.emplace_back(s_glucose_exchange_index,
                                    -glucose_uptake_limit);
  }
  if (nh4_limit_known) {
    lp_bound_overrides.emplace_back(s_nh4_exchange_index,
                                    -nh4_uptake_limit);
  }

  // Legacy / cross-check / fallback mode: a real LP solve on every call.
  // An ACTIVE law whose metabolite has no finite native bound also falls
  // back (its kinetic cap cannot be expressed as an LP bound there).
  if (!BMXChemistry::fba_parametric || BMXChemistry::fba_force_solve ||
      !s_parametric_ok || !glucose_limit_known ||
      (!BMXChemistry::fba_nh4_uptake_none && !nh4_limit_known)) {
    return solve_and_account(particle, time, dt, glucose_uptake_limit,
                             lp_bound_overrides, "");
  }

  // Active-param limit vector, registry order (glucose first, then NH4;
  // see rebuild_param_registry).
  std::vector<double> u_vec;
  u_vec.reserve(s_param_indices.size());
  for (const int reaction_index : s_param_indices) {
    if (reaction_index == s_glucose_exchange_index) {
      u_vec.push_back(glucose_uptake_limit);
    } else if (reaction_index == s_nh4_exchange_index) {
      u_vec.push_back(nh4_uptake_limit);
    }
  }

  if (!u_vec.empty()) {
    for (const auto& bad : s_infeasible_points) {
      bool dominated = true;
      for (std::size_t j = 0; j < bad.size(); ++j) {
        if (!(u_vec[j] <= bad[j])) {
          dominated = false;
          break;
        }
      }
      if (dominated) {
        static bool s_infeasible_warned = false;
        if (!s_infeasible_warned) {
          amrex::Print() << "FBA LP infeasible at or below a previously failed"
                            " uptake point; reporting zero growth and exchange"
                            " there" << std::endl;
          s_infeasible_warned = true;
        }
        return {0.0, 0.0, 0.0};
      }
    }
  }

  if (s_zero_dim_ok) {
    // k = 0: no active uptake laws -- every coupled bound sits at its
    // native value, so the LP is constant and the stored anchor solve
    // serves every call verbatim (bit-identical to D1's anchor-hit
    // path, which served the same constant LP from the 1-region atlas).
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check (parametric anchor) A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }
    accumulate_exchange_ledger_fn(
      s_zero_dim_ledger, particle.volume, dt,
      [](int k) { return s_zero_dim_solution.fluxes[s_exchange_indices[k]]; });
    if (BMXChemistry::fba_debug) {
      append_fba_debug_row(time, particle.particle_id, particle.cell_type,
                           particle.a_in, particle.a_out, glucose_uptake_limit,
                           s_zero_dim_solution.objective,
                           s_zero_dim_solution.objective,
                           s_zero_dim_flux_by_id);
    }
    return {static_cast<Real>(s_zero_dim_solution.objective),
            static_cast<Real>(s_zero_dim_solution.glucose_exchange),
            static_cast<Real>(s_zero_dim_solution.nh4_exchange)};
  }

  const FbaRegion* region = find_region(u_vec);
  if (region != nullptr && u_vec == region->u_anchor) {
    // Anchor fast path: the stored solve's own values, verbatim.
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check (parametric anchor) A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }
    accumulate_exchange_ledger_fn(
      region->ledger_nnz, particle.volume, dt,
      [&region](int k) { return region->v_line[s_exchange_indices[k]]; });
    if (BMXChemistry::fba_debug) {
      append_fba_debug_row(time, particle.particle_id, particle.cell_type,
                           particle.a_in, particle.a_out, glucose_uptake_limit,
                           region->obj_line, region->obj_line,
                           region->flux_by_id);
    }
    return {static_cast<Real>(region->obj_line),
            static_cast<Real>(region->glc_line),
            static_cast<Real>(region->nh4_line)};
  }

  if (region != nullptr) {
    // Affine path: evaluate the certified map at u (mu, glucose and the
    // ledger fluxes are the anchor values plus the slope columns at
    // t = u - anchor).
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check (parametric affine) A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }
    const std::size_t kk = s_param_indices.size();
    std::vector<double> t(kk);
    double mu_value = region->obj_line;
    double glc_value = region->glc_line;
    double nh4_value = region->nh4_line;
    for (std::size_t j = 0; j < kk; ++j) {
      t[j] = u_vec[j] - region->u_anchor[j];
      mu_value += t[j] * region->w_obj[j];
      glc_value += t[j] * region->w_glc[j];
      nh4_value += t[j] * region->w_nh4[j];
    }
    accumulate_exchange_ledger_fn(
      region->ledger_nnz, particle.volume, dt,
      [&region, &t, kk](int k) {
        const std::size_t reaction_index = s_exchange_indices[k];
        double v = region->v_line[reaction_index];
        for (std::size_t j = 0; j < kk; ++j) {
          v += t[j] * region->slopes[reaction_index * kk + j];
        }
        return v;
      });
    if (BMXChemistry::fba_debug) {
      std::unordered_map<std::string, double> flux_by_id;
      flux_by_id.reserve(cache.reactions.size());
      for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
        double v = region->v_line[reaction_index];
        for (std::size_t j = 0; j < kk; ++j) {
          v += t[j] * region->slopes[reaction_index * kk + j];
        }
        flux_by_id.emplace(cache.reactions[reaction_index].id, v);
      }
      append_fba_debug_row(time, particle.particle_id, particle.cell_type,
                           particle.a_in, particle.a_out, glucose_uptake_limit,
                           mu_value, mu_value, flux_by_id);
    }
    return {static_cast<Real>(mu_value), static_cast<Real>(glc_value),
            static_cast<Real>(nh4_value)};
  }

  // Repair: outside the atlas -- one real solve, then try to extend.
  // The per-event line is the atlas-health tripwire (plan: log coverage
  // misses + repair rate every run); repairs are rare by design.
  ++s_repair_count;
  amrex::Print() << "FBA parametric: coverage miss at u=[";
  for (std::size_t j = 0; j < u_vec.size(); ++j) {
    amrex::Print() << (j ? ", " : "") << u_vec[j];
  }
  amrex::Print() << "] (repair #" << s_repair_count << ")" << std::endl;
  if (BMXChemistry::fba_debug) {
    amrex::Print() << "FBA A/C check (parametric repair) A_in=" << particle.a_in
                   << " A_out=" << particle.a_out
                   << " area=" << particle.area
                   << " vol=" << particle.volume
                   << " cap=" << glucose_uptake_limit
                   << std::endl;
  }
  FbaSolution solution = solve_lp_at_bounds(u_vec);
  if (!solution.optimal) {
    // Record the failed point (feasibility is monotone in every u_j), and
    // drop any previously recorded points it dominates.
    s_infeasible_points.erase(
      std::remove_if(s_infeasible_points.begin(), s_infeasible_points.end(),
                     [&u_vec](const std::vector<double>& p) {
                       if (p.size() != u_vec.size()) {
                         return false;
                       }
                       for (std::size_t j = 0; j < u_vec.size(); ++j) {
                         if (!(p[j] <= u_vec[j])) {
                           return false;
                         }
                       }
                       return true;
                     }),
      s_infeasible_points.end());
    s_infeasible_points.push_back(u_vec);
    return {0.0, 0.0, 0.0};  // helper printed the failure
  }
  if (!solution.finite) {
    return {0.0, 0.0, 0.0};  // helper printed the warning
  }
  {
    std::unordered_map<std::string, double> flux_by_id;
    flux_by_id.reserve(cache.reactions.size());
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      flux_by_id.emplace(cache.reactions[reaction_index].id, solution.fluxes[reaction_index]);
    }
    account_and_report(solution, flux_by_id, particle, time, dt, glucose_uptake_limit);
  }
  extend_atlas(solution, u_vec);
  return {static_cast<Real>(solution.objective),
          static_cast<Real>(solution.glucose_exchange),
          static_cast<Real>(solution.nh4_exchange)};
#else
  amrex::Abort("BMX was built without OR-Tools support but use_fba_growth is enabled");
#endif
#endif
}

void
write_exchange_fluxes(int nstep, Real time)
{
  if (s_exchange_ids.empty()) {
    return;
  }

  const int n = static_cast<int>(s_exchange_ids.size());

  // Collective: sum every rank's particle contributions (mirrors the
  // mass-balance ledger's volWgtSum pattern). The result is only valid on
  // the IO processor.
  amrex::ParallelDescriptor::ReduceRealSum(s_step_mol.data(), n,
                                           amrex::ParallelDescriptor::IOProcessorNumber());

  if (amrex::ParallelDescriptor::IOProcessor()) {
    static bool header_written = false;
    const bool with_conc = BMXChemistry::fba_medium_volume_cm3 > 0.0;
    std::ofstream out(BMXChemistry::fba_flux_file,
                      std::ios::out | (header_written ? std::ios::app : std::ios::trunc));
    if (!out.is_open()) {
      amrex::Warning("Failed to open FBA exchange-flux ledger file: " +
                     BMXChemistry::fba_flux_file);
    } else {
      if (!header_written) {
        out << "# FBA exchange-flux ledger: particle-summed net moles exchanged"
               " with the medium per exchange reaction.\n"
               "# Sign convention: positive = net secretion into the medium,"
               " negative = net uptake.\n"
               "# time in hr; step_mol/cum_mol in mol; cum_uM (if present) ="
               " cum_mol / fba_medium_volume_cm3 * 1e9.\n";
        out << "time,step,reaction_id,step_mol,cum_mol";
        if (with_conc) {
          out << ",cum_uM";
        }
        out << '\n';
        header_written = true;
      }

      // Values below this are per-solve numerical dust (real exchanges are
      // ~1e-17 mol per particle-step and up); thresholding before the
      // cumulative update keeps cum_mol == sum of written rows.
      constexpr double flux_row_eps = 1.0e-24;

      out << std::setprecision(12);
      for (int k = 0; k < n; ++k) {
        const double step_mol = std::abs(s_step_mol[k]) < flux_row_eps ? 0.0 : s_step_mol[k];
        s_cum_mol[k] += step_mol;
        if (step_mol == 0.0) {
          continue;
        }
        out << time << ',' << nstep << ',' << s_exchange_ids[k] << ','
            << step_mol << ',' << s_cum_mol[k];
        if (with_conc) {
          out << ',' << s_cum_mol[k] / BMXChemistry::fba_medium_volume_cm3 * 1.0e9;
        }
        out << '\n';
      }
    }
  }

  // Reset the per-step accumulator on all ranks.
  std::fill(s_step_mol.begin(), s_step_mol.end(), 0.0);
}
}
