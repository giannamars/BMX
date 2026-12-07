#include <bmx_fba.H>

#include <AMReX.H>
#include <AMReX_ParallelDescriptor.H>
#include <AMReX_Print.H>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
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

  // ---------------------------------------------------------------------
  // KEGG exchange reaction -> BMX mesh species mapping. This table is the
  // extension point for coupling additional metabolites (e.g. O2, CO2) or
  // additional cell types: add rows mapping an exchange reaction to the
  // mesh component index it depletes/replenishes. Currently only glucose
  // (KEGG C00031) is coupled, mapped to mesh component 0 ("A").
  // ---------------------------------------------------------------------
  struct MeshExchangeSpec
  {
    const char* exchange_reaction;
    int mesh_component;
  };

  static const std::vector<MeshExchangeSpec> mesh_exchange_map = {
    {"R_Ex_C00031", 0},   // D-glucose -> species A
  };

  // ---------------------------------------------------------------------
  // Uptake cap (mmol/gDW/hr) limiting how fast a particle may import
  // glucose from the medium, given the local mesh concentration. Two
  // runtime-selectable laws (chem_species.fba_uptake_law):
  //   linear: transfer_rate [cm/s] * area [cm2] * [A] [mol/cm3]
  //           -> mol/s -> mmol/hr / cell mass [gDW]
  //   monod : v_max [mmol/gDW/hr] * C/(K + C), C = [A] [mol/cm3]
  // Secretion is never capped (the LP's upper bound stays unlimited);
  // only the uptake direction is kinetically limited, as in COMETS.
  // ---------------------------------------------------------------------
  double
  specific_flux_cap_from_concentration(double concentration_mol_per_cm3,
                                       double cell_area_cm2,
                                       double cell_volume_cm3)
  {
    constexpr double seconds_per_hour = 3600.0;
    constexpr double mmol_per_mol = 1000.0;

    const double positive_concentration = std::max(concentration_mol_per_cm3, 0.0);
    const double positive_area = std::max(cell_area_cm2, 0.0);
    const double positive_volume = std::max(cell_volume_cm3, std::numeric_limits<double>::min());
    const double cell_mass_gdw = positive_volume * BMXChemistry::fba_gdw_density;

    if (BMXChemistry::fba_uptake_is_monod) {
      return BMXChemistry::fba_v_max * positive_concentration /
             (BMXChemistry::fba_monod_K + positive_concentration);
    }

    const double total_uptake_mol_per_s =
      BMXChemistry::fba_transfer_rate * positive_area * positive_concentration;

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

    for (auto& reaction : cache.reactions) {
      const auto coefficient_iter = cache.objective_coefficients.find(reaction.id);
      if (coefficient_iter != cache.objective_coefficients.end()) {
        reaction.objective_coefficient = coefficient_iter->second;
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
      for (auto& reaction : cache.reactions) {
        if (reaction.id == biomass_reaction_id) {
          reaction.objective_coefficient = 1.0;
        }
      }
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

    // Locate the mesh-coupled glucose exchange reaction (the solve-cache
    // key source in compute_fba_growth).
    s_glucose_exchange_index = -1;
    for (std::size_t i = 0; i < cache.reactions.size(); ++i) {
      for (const auto& exchange_spec : mesh_exchange_map) {
        if (exchange_spec.mesh_component == 0 &&
            cache.reactions[i].id == exchange_spec.exchange_reaction) {
          s_glucose_exchange_index = static_cast<int>(i);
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
    std::vector<double> fluxes;           // cache.reactions order
    std::vector<double> exchange_fluxes;  // s_exchange_ids order
    // Ascending indices into exchange_fluxes with |flux| >= 1e-12.
    std::vector<int> exchange_nnz;
  };

  // Solve the FBA LP with the glucose exchange variable's lower bound set
  // to glucose_lower_bound (mmol/gDW/hr, negative = uptake capacity) and
  // every other bound from the immutable SBML cache. Refactored verbatim
  // from compute_fba_growth's fresh-solve path; the LP row build walks the
  // precomputed per-metabolite adjacency (cache.metabolite_terms), which
  // reproduces the reaction-ascending SetCoefficient sequence of the
  // nested scan it replaces while dropping its O(n_metabolites x
  // n_reactions) cost.
  FbaSolution
  solve_lp_at_bound(double glucose_lower_bound)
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

      if (static_cast<int>(reaction_index) == s_glucose_exchange_index) {
        lower_bound = glucose_lower_bound;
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

    // Signed specific glucose exchange (mmol/gDW/hr): positive = net uptake
    // from the medium, negative = net secretion back into the medium. The
    // exchange reactions are written "met -->" so the LP flux sign is the
    // opposite of the medium-side convention. No zero-clamp here: glucose
    // secretion returns to the medium through the signed coupling.
    if (s_glucose_exchange_index >= 0) {
      solution.glucose_exchange = -solution.fluxes[s_glucose_exchange_index];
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

    if (!std::isfinite(solution.objective) || !std::isfinite(solution.glucose_exchange)) {
      amrex::Print() << "FBA LP returned non-finite values (mu=" << solution.objective
                     << " exchange=" << solution.glucose_exchange << "); ignoring this solve"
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
#endif
}

void
initialize_from_sbml(const std::string& sbml_file)
{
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

  print_exchange_bounds();

#ifdef BMX_USE_ORTOOLS
  (void)run_ortools_smoke_test();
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
  return {0.0, 0.0};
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
    return {0.0, 0.0};
  }

#ifdef BMX_USE_ORTOOLS
  // -------------------------------------------------------------------
  // LP solve cache, keyed on the effective glucose uptake bound. The
  // LP's only mesh-dependent input is the glucose exchange lower bound:
  // every other bound, the stoichiometry and the objective come from the
  // immutable SBML cache. With fba_uptake_law = none that bound is the
  // SBML native one and never changes, so without this cache the
  // identical LP would be rebuilt and cold-solved for every particle at
  // every step. With the kinetic laws (linear/monod) the cached solution
  // is reused only when the freshly computed effective bound is
  // bit-identical to the cached one: an exact dedup, never an
  // approximation. Per-call accounting (exchange-flux ledger and debug
  // CSV row) still runs on every call below.
  // -------------------------------------------------------------------
  static bool s_cached_solve_valid = false;
  static double s_cached_uptake_limit = 0.0;
  static double s_cached_objective = 0.0;
  static double s_cached_glucose_exchange = 0.0;
  static std::unordered_map<std::string, double> s_cached_flux_by_id;
  static std::vector<double> s_cached_exchange_fluxes;  // s_exchange_ids order
  // Ascending indices into s_cached_exchange_fluxes with |flux| >= 1e-12;
  // rebuilt with every fresh solve so it always pairs with the stored
  // flux vector. Lets the ledger accumulate only live reactions.
  static std::vector<int> s_cached_exchange_nnz;

  const double glucose_cap = BMXChemistry::fba_uptake_none
    ? 0.0
    : specific_flux_cap_from_concentration(particle.a_out, particle.area, particle.volume);
  // Effective glucose uptake limit applied this solve (mmol/gDW/hr); used
  // as the cache key and for the debug CSV's uptake_limit column. With the
  // kinetic law it is min(native bound, kinetic cap); with law = none it
  // is the native bound. Identical to -max(lower_bound, -cap) as applied
  // to the LP variable below.
  double glucose_uptake_limit = 0.0;
  bool limit_known = false;
  if (s_glucose_exchange_index >= 0 &&
      std::isfinite(cache.reactions[s_glucose_exchange_index].lower_bound)) {
    glucose_uptake_limit = -cache.reactions[s_glucose_exchange_index].lower_bound;
    if (!BMXChemistry::fba_uptake_none) {
      glucose_uptake_limit = std::min(glucose_uptake_limit, glucose_cap);
    }
    limit_known = true;
  }

  if (limit_known && s_cached_solve_valid &&
      glucose_uptake_limit == s_cached_uptake_limit) {
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check (cached solve) A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }
    accumulate_exchange_ledger(s_cached_exchange_fluxes, s_cached_exchange_nnz,
                               particle.volume, dt);
    if (BMXChemistry::fba_debug) {
      append_fba_debug_row(time, particle.particle_id, particle.cell_type,
                           particle.a_in, particle.a_out, glucose_uptake_limit,
                           s_cached_objective, s_cached_objective,
                           s_cached_flux_by_id);
    }
    return {static_cast<Real>(s_cached_objective),
            static_cast<Real>(s_cached_glucose_exchange)};
  }

  if (BMXChemistry::fba_debug) {
    amrex::Print() << "FBA A/C check A_in=" << particle.a_in
                   << " A_out=" << particle.a_out
                   << " area=" << particle.area
                   << " vol=" << particle.volume
                   << " cap=" << glucose_uptake_limit
                   << std::endl;
  }

  // The LP's glucose variable takes the effective uptake limit computed
  // above: with the kinetic laws -glucose_uptake_limit ==
  // max(native lower bound, -kinetic cap); with law = none it is the
  // native bound itself (exact double negation). limit_known is false
  // only for models whose native glucose exchange bound is non-finite;
  // the pass-through then leaves the LP at the native bound.
  FbaSolution solution = solve_lp_at_bound(
    limit_known
      ? -glucose_uptake_limit
      : (s_glucose_exchange_index >= 0
           ? cache.reactions[s_glucose_exchange_index].lower_bound
           : 0.0));
  if (!solution.optimal || !solution.finite) {
    // A failed LP must not remove mass from the medium: report zero
    // growth and zero exchange. The helper's warnings surface failures.
    return {0.0, 0.0};
  }

  const double objective_value = solution.objective;
  const double glucose_exchange = solution.glucose_exchange;

  std::unordered_map<std::string, double> flux_by_id;
  flux_by_id.reserve(cache.reactions.size());
  for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
    flux_by_id.emplace(cache.reactions[reaction_index].id, solution.fluxes[reaction_index]);
  }

  // Store the solve in the cache (dense exchange-flux vector in
  // s_exchange_ids order for the ledger, full flux map for the debug CSV)
  // before accumulating this call's ledger row. Only OPTIMAL finite solves
  // reach this point, and the cache is only keyed when the effective
  // glucose bound was determinable.
  s_cached_exchange_fluxes = solution.exchange_fluxes;
  s_cached_exchange_nnz = solution.exchange_nnz;
  if (limit_known) {
    s_cached_uptake_limit = glucose_uptake_limit;
    s_cached_objective = objective_value;
    s_cached_glucose_exchange = glucose_exchange;
    s_cached_flux_by_id = flux_by_id;
    s_cached_solve_valid = true;
  }

  // Exchange-flux ledger, debug stdout and per-particle tracking CSV row
  // (shared post-processing of a fresh solve).
  account_and_report(solution, flux_by_id, particle, time, dt, glucose_uptake_limit);

  return {static_cast<Real>(objective_value), static_cast<Real>(glucose_exchange)};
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
