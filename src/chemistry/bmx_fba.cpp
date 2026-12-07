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
  apply_lexicographic_canonicalization(double glucose_lower_bound, FbaSolution& solution)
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

      if (static_cast<int>(reaction_index) == s_glucose_exchange_index) {
        lower_bound = glucose_lower_bound;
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
    }
    if (s_glucose_exchange_index >= 0) {
      solution.glucose_exchange = -solution.fluxes[s_glucose_exchange_index];
    }
  }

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

    // Stage-1 per-variable basis state for the lexicographic fixing
    // stages (see apply_lexicographic_canonicalization).
    solution.stage1_status.reserve(flux_variables.size());
    solution.stage1_reduced_cost.reserve(flux_variables.size());
    for (const auto* variable : flux_variables) {
      solution.stage1_status.push_back(static_cast<int>(variable->basis_status()));
      solution.stage1_reduced_cost.push_back(variable->reduced_cost());
    }

    // Signed specific glucose exchange (mmol/gDW/hr): positive = net uptake
    // from the medium, negative = net secretion back into the medium. The
    // exchange reactions are written "met -->" so the LP flux sign is the
    // opposite of the medium-side convention. No zero-clamp here: glucose
    // secretion returns to the medium through the signed coupling.
    if (s_glucose_exchange_index >= 0) {
      solution.glucose_exchange = -solution.fluxes[s_glucose_exchange_index];
      solution.glucose_reduced_cost =
        flux_variables[s_glucose_exchange_index]->reduced_cost();
    }

    // Lexicographic canonicalization (pFBA + unique-vertex tie-break):
    // re-solve for the canonical flux distribution at the optimum (see
    // apply_lexicographic_canonicalization). Overwrites the stage-1
    // fluxes only; objective and glucose reduced cost stay stage-1 so
    // the parametric certificate is unaffected, and the exchange ledger
    // below sees the canonical fluxes.
    if (BMXChemistry::fba_pfba && s_objective_reaction_indices.size() == 1) {
      apply_lexicographic_canonicalization(glucose_lower_bound, solution);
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

  // One fresh LP solve plus per-call accounting: the legacy path (also
  // the cross-check and fallback modes). ac_mode extends the debug A/C
  // check tag ("" on the legacy path).
  FbaResult
  solve_and_account(const ParticleInput& particle, Real time, Real dt,
                    double glucose_uptake_limit, double glucose_lp_bound,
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

    FbaSolution solution = solve_lp_at_bound(glucose_lp_bound);
    if (!solution.optimal || !solution.finite) {
      // A failed LP must not remove mass from the medium: report zero
      // growth and zero exchange. The helper's warnings surface failures.
      return {0.0, 0.0};
    }

    std::unordered_map<std::string, double> flux_by_id;
    flux_by_id.reserve(cache.reactions.size());
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      flux_by_id.emplace(cache.reactions[reaction_index].id, solution.fluxes[reaction_index]);
    }
    account_and_report(solution, flux_by_id, particle, time, dt, glucose_uptake_limit);
    return {static_cast<Real>(solution.objective),
            static_cast<Real>(solution.glucose_exchange)};
  }

  // ---------------------------------------------------------------------
  // Bounds-parametric LP cache (manylp-style, specialized to the single
  // parameter this model exposes). The LP family here shares constraint
  // matrix and objective; the ONLY bound that changes between calls is
  // the glucose exchange lower bound -u (u = effective uptake limit).
  // Certificate (basis-free): with the dual feasible at a solved anchor
  // (dual feasibility is bounds-independent), weak duality gives
  // z(u) <= d(u) = z_b - s_glc*(u - u_b) everywhere, while the secant
  // flux line v(u) = v_a + (u - u_a)*w, wherever primal feasible, gives
  // z(u) >= l(u) = z_a + (u - u_a)*w_obj. If w_obj == -s_glc the lines
  // coincide and v(u) is optimal at every u where it is primal feasible;
  // the certified interval is the exact scalar intersection of all
  // reaction bound constraints along the line (S*v = 0 holds
  // identically). Regions are built at init from a few probe solves and
  // extended at runtime after repair solves; every certificate or
  // validation failure falls back to per-call solves (never wrong
  // answers, only slower).
  // ---------------------------------------------------------------------
  struct FbaRegion
  {
    // Certified parameter interval [u_lo, u_hi] in uptake-limit space
    // (u >= 0; u_hi may be +infinity).
    double u_lo = 0.0;
    double u_hi = 0.0;
    // Affine map reference point (the anchor the line is stored at).
    double u_line = 0.0;
    double obj_line = 0.0;   // biomass objective at u_line (1/hr)
    double glc_line = 0.0;   // signed glucose exchange at u_line (+ = uptake)
    double w_obj = 0.0;      // d(objective)/du
    double w_glc = 0.0;      // d(glucose exchange)/du
    // Dense flux vector at u_line and slope, cache.reactions order.
    std::vector<double> v_line;
    std::vector<double> w;
    // Certificate: glucose reduced cost s_glc taken at fresh anchor
    // u_cert; w_obj == -s_glc was verified at build time.
    double s_glc = 0.0;
    double u_cert = 0.0;
    // Ledger support: ascending s_exchange_ids indices this region can
    // produce nonzero values for (anchor nnz union supp(w) on
    // exchanges). The accumulator's 1e-12 re-check reduces the anchor
    // path to exactly the anchor's own nonzero set.
    std::vector<int> ledger_nnz;
    // flux_by_id at the anchor (built once) so the anchor fast path
    // reproduces the former cached path's debug CSV bytes exactly.
    std::unordered_map<std::string, double> flux_by_id;
  };

  // Certified regions sorted by u_lo; read-only after init except for
  // extend_atlas (the call site is serial).
  std::vector<FbaRegion> s_regions;
  bool s_parametric_ok = false;
  // Largest u known infeasible (feasibility is monotone in u); -1 = none.
  double s_infeasible_below = -1.0;
  constexpr int kMaxFbaRegions = 64;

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

  // Core region construction from an anchor (dense flux vector v_a at
  // bound u_a, objective obj_a, signed glucose exchange glc_a) and a
  // fresh solved anchor solution_b at u_b (carrying the glucose reduced
  // cost used as the certificate). Returns false when the certificate
  // fails (interior breakpoint between the anchors); the region is then
  // not installed and callers fall back to per-call solves.
  bool
  build_region_core(const std::vector<double>& v_a,
                    double obj_a, double glc_a, double u_a,
                    const FbaSolution& solution_b, double u_b,
                    FbaRegion& region)
  {
    const std::size_t n = cache.reactions.size();
    if (v_a.size() != n || solution_b.fluxes.size() != n || u_b == u_a) {
      return false;
    }

    const double du = u_b - u_a;
    region.u_line = u_a;
    region.obj_line = obj_a;
    region.glc_line = glc_a;
    region.v_line = v_a;
    region.w.assign(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
      region.w[i] = (solution_b.fluxes[i] - v_a[i]) / du;
    }
    region.w_obj = (solution_b.objective - obj_a) / du;
    region.w_glc = (s_glucose_exchange_index >= 0)
      ? -region.w[s_glucose_exchange_index] : 0.0;

    // Certificate: the secant objective slope must equal the fresh
    // anchor's dual slope. A mismatch means an interior breakpoint in
    // the value function; the affine line is not certified.
    region.s_glc = solution_b.glucose_reduced_cost;
    region.u_cert = u_b;
    const double dual_slope = -region.s_glc;
    if (std::abs(region.w_obj - dual_slope) >
        1.0e-6 * std::max(1.0, std::abs(region.w_obj))) {
      return false;
    }

    // Certified interval: intersect the moving affine flux line with
    // every reaction's bounds. Glucose's lower bound is the parameter
    // itself (v_glc(u) = c0 + u*w_glc_var must satisfy -u <= v_glc(u)).
    double u_lo = 0.0;
    double u_hi = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < n; ++i) {
      const double wi = region.w[i];
      if (static_cast<int>(i) == s_glucose_exchange_index) {
        const double c0 = region.v_line[i] - u_a * wi;
        const double wc = wi + 1.0;  // d(v_glc + u)/du
        if (wc > 1.0e-12) {
          u_lo = std::max(u_lo, -c0 / wc);
        } else if (wc < -1.0e-12) {
          u_hi = std::min(u_hi, -c0 / wc);
        }
        const double upper = cache.reactions[i].upper_bound;
        if (std::isfinite(upper)) {
          if (wi > 1.0e-12) {
            u_hi = std::min(u_hi, u_a + (upper - region.v_line[i]) / wi);
          } else if (wi < -1.0e-12) {
            u_lo = std::max(u_lo, u_a + (upper - region.v_line[i]) / wi);
          }
        }
        continue;
      }
      if (std::abs(wi) <= 1.0e-9 && std::abs(region.v_line[i]) <= 1.0e-9) {
        // Dust pair: the pFBA/vertex solution leaves reduced-cost dust
        // (observed |v| <= ~4e-12) on reactions that are truly zero on the
        // ray, and the dust pattern differs between anchors, which would
        // clip every chord exactly at its anchor pair. Real fluxes sit
        // orders of magnitude above this (top-flux scale / u0); skipping
        // the pair can only mispredict a <=1e-9-scale flux by <=1e-9,
        // far below the ledger's own 1e-12-reported entries' significance.
        continue;
      }
      const double li = cache.reactions[i].lower_bound;
      const double ui = cache.reactions[i].upper_bound;
      if (wi > 0.0) {
        if (std::isfinite(li)) {
          u_lo = std::max(u_lo, u_a + (li - region.v_line[i]) / wi);
        }
        if (std::isfinite(ui)) {
          u_hi = std::min(u_hi, u_a + (ui - region.v_line[i]) / wi);
        }
      } else {
        if (std::isfinite(li)) {
          u_hi = std::min(u_hi, u_a + (li - region.v_line[i]) / wi);
        }
        if (std::isfinite(ui)) {
          u_lo = std::max(u_lo, u_a + (ui - region.v_line[i]) / wi);
        }
      }
    }

    // Edge band: widen by ~1e-9 to absorb interval-arithmetic rounding;
    // flux violations at the edges stay at numerical dust level. Leave
    // an infinite side untouched.
    const double band = 1.0e-9 * std::max(1.0, std::abs(u_a));
    if (std::isfinite(u_lo)) {
      u_lo -= band;
    }
    if (std::isfinite(u_hi)) {
      u_hi += band;
    }
    if (!(u_lo <= u_hi)) {
      return false;
    }
    // The atlas covers the runtime query domain u in [0, u0] (u is always
    // min(native bound, kinetic cap), never above the native bound); clip a
    // chord's feasible interval there so the atlas log stays meaningful.
    if (s_glucose_exchange_index >= 0 && std::isfinite(u_hi)) {
      u_hi = std::min(
        u_hi, -cache.reactions[s_glucose_exchange_index].lower_bound);
    }
    region.u_lo = u_lo;
    region.u_hi = u_hi;

    // Ledger support: anchor's exchange nnz union supp(w) on exchanges,
    // ascending.
    region.ledger_nnz.clear();
    std::vector<int> anchor_nnz;
    std::vector<int> slope_supp;
    for (std::size_t k = 0; k < s_exchange_indices.size(); ++k) {
      const std::size_t reaction_index = s_exchange_indices[k];
      if (!(std::abs(v_a[reaction_index]) < 1.0e-12)) {
        anchor_nnz.push_back(static_cast<int>(k));
      }
      if (region.w[reaction_index] != 0.0) {
        slope_supp.push_back(static_cast<int>(k));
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

  // Insert a region keeping s_regions sorted by u_lo; skips regions
  // fully contained in an existing one and enforces the atlas size cap.
  void
  add_region(FbaRegion&& region)
  {
    for (const auto& existing : s_regions) {
      if (region.u_lo >= existing.u_lo && region.u_hi <= existing.u_hi) {
        return;
      }
    }
    if (s_regions.size() >= kMaxFbaRegions) {
      static bool warned = false;
      if (!warned) {
        amrex::Print() << "FBA parametric atlas full (" << kMaxFbaRegions
                       << " regions); further regions not stored" << std::endl;
        warned = true;
      }
      return;
    }
    const auto insert_at = std::lower_bound(
      s_regions.begin(), s_regions.end(), region.u_lo,
      [](const FbaRegion& r, double value) { return r.u_lo < value; });
    s_regions.insert(insert_at, std::move(region));
  }

  // Region lookup: exact anchor hits first (the law=none production path
  // always lands here), then interval membership (regions carry a 1e-9
  // edge band).
  const FbaRegion*
  find_region(double u)
  {
    for (const auto& region : s_regions) {
      if (u == region.u_line) {
        return &region;
      }
    }
    for (const auto& region : s_regions) {
      if (u >= region.u_lo && u <= region.u_hi) {
        return &region;
      }
    }
    return nullptr;
  }

  // Runtime atlas extension after a repair solve: pair the fresh solve
  // with the nearest existing region anchor and certify the region
  // between them. Quietly does nothing when parametric mode is off or
  // the certificate fails (the fresh solve already served this call).
  void
  extend_atlas(const FbaSolution& solution, double u)
  {
    if (!s_parametric_ok || s_regions.empty() ||
        s_regions.size() >= kMaxFbaRegions) {
      return;
    }
    const FbaRegion* nearest = nullptr;
    double best = std::numeric_limits<double>::infinity();
    for (const auto& region : s_regions) {
      const double dist = std::abs(u - region.u_line);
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
                           nearest->glc_line, nearest->u_line,
                           solution, u, region)) {
      return;
    }
    add_region(std::move(region));
  }

  // Init-time atlas seeding: probe the LP at the native glucose uptake
  // bound and half of it, certify a region, validate it at the midpoint
  // against a fresh solve, then extend coverage toward u = 0 by halving.
  // Any failure leaves s_parametric_ok = false (per-call solves, the
  // pre-parametric behavior), never wrong answers. Runs again on
  // restart (initialize_from_sbml re-entry): state is cleared first, so
  // the rebuild is idempotent.
  void
  build_parametric_regions()
  {
    s_regions.clear();
    s_parametric_ok = false;
    s_infeasible_below = -1.0;

    if (!BMXChemistry::fba_parametric) {
      return;
    }
    if (s_glucose_exchange_index < 0) {
      amrex::Print() << "FBA parametric cache disabled: no mesh-coupled "
                        "glucose exchange reaction" << std::endl;
      return;
    }
    const double u0 = -cache.reactions[s_glucose_exchange_index].lower_bound;
    if (!std::isfinite(u0) || u0 <= 0.0) {
      amrex::Print() << "FBA parametric cache disabled: non-positive or "
                        "non-finite glucose uptake bound " << u0 << std::endl;
      return;
    }

    const FbaSolution solution_a = solve_lp_at_bound(-u0);
    if (!solution_a.optimal || !solution_a.finite) {
      amrex::Print() << "FBA parametric cache disabled: probe solve at u="
                     << u0 << " failed" << std::endl;
      return;
    }
    const double u_half = 0.5 * u0;
    const FbaSolution solution_b = solve_lp_at_bound(-u_half);
    if (!solution_b.optimal || !solution_b.finite) {
      amrex::Print() << "FBA parametric cache disabled: probe solve at u="
                     << u_half << " failed" << std::endl;
      return;
    }

    FbaRegion region;
    if (!build_region_core(solution_a.fluxes, solution_a.objective,
                           solution_a.glucose_exchange, u0,
                           solution_b, u_half, region)) {
      amrex::Print() << "FBA parametric cache disabled: certificate failed "
                        "between u=" << u_half << " and u=" << u0 << std::endl;
      return;
    }
    s_regions.push_back(std::move(region));
    const FbaRegion& first = s_regions.front();

    // Midpoint validation at 0.75*u0: a fresh solve must agree with the
    // affine map on the objective and the signed glucose exchange (the
    // two values the mesh coupling consumes), and its own dual slope
    // must reproduce the certificate. Other exchanges may differ where
    // the LP has alternative optima (degenerate vertices, e.g. O2/H2O);
    // their largest deviation is logged as information only.
    const double u_mid = 0.75 * u0;
    const FbaSolution solution_mid = solve_lp_at_bound(-u_mid);
    bool midpoint_ok = solution_mid.optimal && solution_mid.finite;
    if (midpoint_ok) {
      const double t = u_mid - first.u_line;
      const double mu_affine = first.obj_line + t * first.w_obj;
      const double glc_affine = first.glc_line + t * first.w_glc;
      midpoint_ok =
        std::abs(mu_affine - solution_mid.objective) <=
          1.0e-9 * std::max(1.0, std::abs(solution_mid.objective)) &&
        std::abs(glc_affine - solution_mid.glucose_exchange) <=
          1.0e-9 * std::max(1.0, std::abs(solution_mid.glucose_exchange)) &&
        std::abs(solution_mid.glucose_reduced_cost + first.w_obj) <=
          1.0e-6 * std::max(1.0, std::abs(first.w_obj));
      double max_dev = 0.0;
      std::string max_dev_id;
      for (const int k : first.ledger_nnz) {
        const std::size_t r = s_exchange_indices[k];
        const double affine_k = first.v_line[r] + t * first.w[r];
        const double dev = std::abs(affine_k - solution_mid.fluxes[r]);
        if (dev > max_dev) {
          max_dev = dev;
          max_dev_id = s_exchange_ids[k];
        }
      }
      amrex::Print() << "FBA parametric midpoint validation at u=" << u_mid
                     << ": " << (midpoint_ok ? "PASS" : "FAIL")
                     << " (max exchange dev " << max_dev;
      if (!max_dev_id.empty()) {
        amrex::Print() << " on " << max_dev_id;
      }
      amrex::Print() << ")" << std::endl;
    }
    if (!midpoint_ok) {
      amrex::Print() << "FBA parametric cache disabled: midpoint validation "
                        "failed; falling back to per-call LP solves"
                     << std::endl;
      s_regions.clear();
      return;
    }

    // Extend coverage toward u = 0 by halving from the covered floor,
    // tiling [floor, u0] with one region per probe. Each fresh probe is
    // paired with the PREVIOUS probe rather than the u0 anchor: chords
    // between distant anchors leave the bound box immediately outside
    // their own anchor pair, so adjacent probes are used -- for any two
    // optimal anchors the value function is concave in u and equals the
    // secant at both ends while staying below the dual line everywhere,
    // so z(u) = secant(u) across the whole segment; the interval walk may
    // widen it further where the line stays feasible. Two clipping
    // mechanisms make one-region coverage unreachable here (verified by
    // instrumentation): with pFBA off, the +-1000 pseudo-bounds let the LP
    // park ~1000-magnitude degenerate loop fluxes on different internal
    // reactions at different u (e.g. one reaction carries v=998.7 at u0
    // and v=0 at u0/2); with pFBA on the loops are gone (the L1 norm
    // exactly halves with u) but the L1-optimal face is flat along the
    // free exchanges (H2O/O2 can be rerouted through L1-neutral cycles),
    // so the canonical fluxes still switch between alternative optima at
    // different u and a chord is only feasible across its own segment.
    // The tiling is the certified representation of that piecewise map.
    // Halving reaches a noise floor near u0/2^13 where GLOP reduced-cost
    // dust breaks the certificate; below that, runtime repair solves take
    // over (cost parity with per-call solving).
    int probes = 0;
    FbaSolution solution_prev = solution_b;
    double u_prev = u_half;
    while (probes < 16) {
      double floor_covered = std::numeric_limits<double>::infinity();
      for (const auto& r : s_regions) {
        floor_covered = std::min(floor_covered, r.u_lo);
      }
      if (!std::isfinite(floor_covered) || floor_covered <= 1.0e-12 * u0) {
        break;
      }
      const double u_next = 0.5 * floor_covered;
      FbaSolution solution_c = solve_lp_at_bound(-u_next);
      if (!solution_c.optimal || !solution_c.finite) {
        amrex::Print() << "FBA parametric: probe solve at u=" << u_next
                       << " failed; coverage stops at u=" << floor_covered
                       << std::endl;
        break;
      }
      FbaRegion extra;
      bool built = build_region_core(
        solution_prev.fluxes, solution_prev.objective,
        solution_prev.glucose_exchange, u_prev, solution_c, u_next, extra);
      if (!built) {
        // Fall back to the u0 anchor: its chord is far wider, so the
        // secant slope is far less noise-amplified at tiny u (GLOP
        // reduced-cost dust grows as the objective shrinks).
        built = build_region_core(
          solution_a.fluxes, solution_a.objective,
          solution_a.glucose_exchange, u0, solution_c, u_next, extra);
      }
      if (!built) {
        amrex::Print() << "FBA parametric: certificate failed below u="
                       << floor_covered << "; coverage stops there" << std::endl;
        break;
      }
      add_region(std::move(extra));
      solution_prev = std::move(solution_c);
      u_prev = u_next;
      ++probes;
    }

    s_parametric_ok = true;
    amrex::Print() << "FBA parametric atlas: " << s_regions.size()
                   << " region(s), " << probes << " extra probe(s)" << std::endl;
    for (const auto& r : s_regions) {
      std::size_t slope_support = 0;
      for (const int k : r.ledger_nnz) {
        if (r.w[s_exchange_indices[k]] != 0.0) {
          ++slope_support;
        }
      }
      amrex::Print() << "  u in [" << r.u_lo << ", " << r.u_hi
                     << "] u_line=" << r.u_line
                     << " w_obj=" << r.w_obj
                     << " s_glc=" << r.s_glc
                     << " ledger_support=" << r.ledger_nnz.size()
                     << " (supp(w)=" << slope_support << ")" << std::endl;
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
  // Bounds-parametric LP cache (manylp-style; see the FbaRegion notes).
  // The LP's only mesh-dependent input is the glucose exchange lower
  // bound: every other bound, the stoichiometry and the objective come
  // from the immutable SBML cache. The effective uptake limit u
  // (computed below) is looked up in the certified region atlas built
  // at init:
  //   - exact anchor hit -> stored solve values, no arithmetic,
  //   - inside a region  -> affine evaluation v(u) = v_line + (u-u_line)*w,
  //   - outside          -> one real solve + atlas extension (repair).
  // chem_species.fba_parametric = 0 or fba_force_solve = 1 bypasses the
  // atlas and solves on every call (legacy / cross-check behavior).
  // -------------------------------------------------------------------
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

  // LP bound handed to the solver: with limit_known it is exactly
  // -glucose_uptake_limit; the pass-through (no finite native bound)
  // leaves the LP at the native bound.
  const double glucose_lp_bound = limit_known
    ? -glucose_uptake_limit
    : (s_glucose_exchange_index >= 0
         ? cache.reactions[s_glucose_exchange_index].lower_bound
         : 0.0);

  // Legacy / cross-check / fallback mode: a real LP solve on every call.
  if (!BMXChemistry::fba_parametric || BMXChemistry::fba_force_solve ||
      !s_parametric_ok || !limit_known) {
    return solve_and_account(particle, time, dt, glucose_uptake_limit,
                             glucose_lp_bound, "");
  }

  const double u = glucose_uptake_limit;
  if (u <= s_infeasible_below) {
    // Feasibility is monotone in u for this LP family (lowering the
    // uptake bound only shrinks the feasible box), so a failed solve at
    // u* condemns everything below it.
    static bool s_infeasible_warned = false;
    if (!s_infeasible_warned) {
      amrex::Print() << "FBA LP infeasible for glucose uptake limits <= "
                     << s_infeasible_below
                     << "; reporting zero growth and exchange there"
                     << std::endl;
      s_infeasible_warned = true;
    }
    return {0.0, 0.0};
  }

  const FbaRegion* region = find_region(u);
  if (region != nullptr && u == region->u_line) {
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
            static_cast<Real>(region->glc_line)};
  }

  if (region != nullptr) {
    // Affine path: evaluate the certified line at u.
    if (BMXChemistry::fba_debug) {
      amrex::Print() << "FBA A/C check (parametric affine) A_in=" << particle.a_in
                     << " A_out=" << particle.a_out
                     << " area=" << particle.area
                     << " vol=" << particle.volume
                     << " cap=" << glucose_uptake_limit
                     << std::endl;
    }
    const double t = u - region->u_line;
    const double mu_value = region->obj_line + t * region->w_obj;
    const double glc_value = region->glc_line + t * region->w_glc;
    accumulate_exchange_ledger_fn(
      region->ledger_nnz, particle.volume, dt,
      [&region, t](int k) {
        const std::size_t reaction_index = s_exchange_indices[k];
        return region->v_line[reaction_index] + t * region->w[reaction_index];
      });
    if (BMXChemistry::fba_debug) {
      std::unordered_map<std::string, double> flux_by_id;
      flux_by_id.reserve(cache.reactions.size());
      for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
        flux_by_id.emplace(cache.reactions[reaction_index].id,
                           region->v_line[reaction_index] + t * region->w[reaction_index]);
      }
      append_fba_debug_row(time, particle.particle_id, particle.cell_type,
                           particle.a_in, particle.a_out, glucose_uptake_limit,
                           mu_value, mu_value, flux_by_id);
    }
    return {static_cast<Real>(mu_value), static_cast<Real>(glc_value)};
  }

  // Repair: outside the atlas -- one real solve, then try to extend.
  if (BMXChemistry::fba_debug) {
    amrex::Print() << "FBA A/C check (parametric repair) A_in=" << particle.a_in
                   << " A_out=" << particle.a_out
                   << " area=" << particle.area
                   << " vol=" << particle.volume
                   << " cap=" << glucose_uptake_limit
                   << std::endl;
  }
  FbaSolution solution = solve_lp_at_bound(-u);
  if (!solution.optimal) {
    s_infeasible_below = std::max(s_infeasible_below, u);
    return {0.0, 0.0};  // helper printed the failure
  }
  if (!solution.finite) {
    return {0.0, 0.0};  // helper printed the warning
  }
  {
    std::unordered_map<std::string, double> flux_by_id;
    flux_by_id.reserve(cache.reactions.size());
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      flux_by_id.emplace(cache.reactions[reaction_index].id, solution.fluxes[reaction_index]);
    }
    account_and_report(solution, flux_by_id, particle, time, dt, glucose_uptake_limit);
  }
  extend_atlas(solution, u);
  return {static_cast<Real>(solution.objective),
          static_cast<Real>(solution.glucose_exchange)};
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
