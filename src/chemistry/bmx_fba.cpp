#include <bmx_fba.H>

#include <AMReX.H>
#include <AMReX_Print.H>

#include <algorithm>
#include <cmath>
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
// (e.g. the conda-forge build) keep them in libsbml; qualify them here so the
// unqualified uses below work with both.
using namespace libsbml;
#endif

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
    std::unordered_map<std::string, std::string> lower_bound_ids;
    std::unordered_map<std::string, std::string> upper_bound_ids;
    std::unordered_map<std::string, double> parameter_values;
    std::unordered_map<std::string, double> objective_coefficients;
    bool objective_is_maximize = true;
    bool ready = false;
  };

  FbaCache cache;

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
                            double glucose_cap,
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
                       double glucose_cap,
                       double mu_hr,
                       double objective_value,
                       const std::unordered_map<std::string, double>& flux_by_id)
  {
    static bool header_written = false;
    static std::ofstream out;

    if (!out.is_open()) {
      out.open("fba_tracking.csv", std::ios::out | std::ios::trunc);
    }

    if (!out.is_open()) {
      return;
    }

    if (!header_written) {
      out << "time,particle_id,cell_type,a_in,a_out,glucose_cap,mu_hr,objective_value"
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
        << glucose_cap << ','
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

    struct ExchangeOverride
    {
      const char* reaction_id;
      double uptake_limit;
    };

    // Default medium for the fungi FBA example.
    // Edit this table if you want to remap BMX’s A/B/C/D/E/F species to
    // different KEGG exchange reactions or change the uptake limits.
    static constexpr ExchangeOverride exchange_overrides[] = {
      {"R_Ex_C00031", 0.11},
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
compute_fba_growth(const ParticleInput& particle, Real time)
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
  operations_research::MPSolver solver(
    "bmx_fba_growth_lp",
    operations_research::MPSolver::GLOP_LINEAR_PROGRAMMING);

  const double infinity = solver.infinity();
  std::vector<operations_research::MPVariable*> flux_variables;
  flux_variables.reserve(cache.reactions.size());
  const double glucose_cap = specific_flux_cap_from_concentration(particle.a_out, particle.area, particle.volume);

  for (const auto& reaction : cache.reactions) {
    double lower_bound = std::isfinite(reaction.lower_bound) ? reaction.lower_bound : -infinity;
    const double upper_bound = std::isfinite(reaction.upper_bound) ? reaction.upper_bound : infinity;

    for (const auto& exchange_spec : mesh_exchange_map) {
      if (reaction.id == exchange_spec.exchange_reaction) {
        // Kinetically cap the uptake direction only (negative flux);
        // secretion (positive flux) stays limited by the SBML upper bound.
        lower_bound = std::max(lower_bound, -glucose_cap);

        if (BMXChemistry::fba_debug) {
          amrex::Print() << "FBA A/C check A_in=" << particle.a_in
                         << " A_out=" << particle.a_out
                         << " area=" << particle.area
                         << " vol=" << particle.volume
                         << " cap=" << glucose_cap
                         << std::endl;
        }
      }
    }

    flux_variables.push_back(solver.MakeNumVar(lower_bound, upper_bound, reaction.id));
  }

  for (std::size_t metabolite_index = 0; metabolite_index < cache.metabolite_ids.size(); ++metabolite_index) {
    auto* constraint = solver.MakeRowConstraint(0.0, 0.0, cache.metabolite_ids[metabolite_index]);
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      for (const auto& term : cache.reactions[reaction_index].stoichiometry) {
        if (static_cast<std::size_t>(term.first) == metabolite_index) {
          constraint->SetCoefficient(flux_variables[reaction_index], term.second);
        }
      }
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
    // A failed LP must not remove mass from the medium: report zero growth
    // and zero exchange. The warning above surfaces persistent failures.
    return {0.0, 0.0};
  }

  const double objective_value = objective->Value();
  std::unordered_map<std::string, double> flux_by_id;
  flux_by_id.reserve(cache.reactions.size());
  for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
    flux_by_id.emplace(cache.reactions[reaction_index].id, flux_variables[reaction_index]->solution_value());
  }

  // Signed specific glucose exchange (mmol/gDW/hr): positive = net uptake
  // from the medium, negative = net secretion back into the medium. The
  // exchange reactions are written "met -->" so the LP flux sign is the
  // opposite of the medium-side convention. No zero-clamp here: glucose
  // secretion returns to the medium through the signed coupling.
  double glucose_exchange = 0.0;
  for (const auto& exchange_spec : mesh_exchange_map) {
    if (exchange_spec.mesh_component == 0) {
      const auto flux_it = flux_by_id.find(exchange_spec.exchange_reaction);
      if (flux_it != flux_by_id.end()) {
        glucose_exchange = -flux_it->second;
      }
    }
  }

  if (!std::isfinite(objective_value) || !std::isfinite(glucose_exchange)) {
    amrex::Print() << "FBA LP returned non-finite values (mu=" << objective_value
                   << " exchange=" << glucose_exchange << "); ignoring this solve"
                   << std::endl;
    return {0.0, 0.0};
  }
  if (BMXChemistry::fba_debug) {
    amrex::Print() << "FBA objective value=" << objective_value << std::endl;
    amrex::Print() << "FBA exchange flux summary:";
    bool printed_any_flux = false;
    for (std::size_t reaction_index = 0; reaction_index < cache.reactions.size(); ++reaction_index) {
      const auto& reaction = cache.reactions[reaction_index];
      if (reaction.id.rfind("R_Ex_", 0) != 0 && reaction.id.rfind("EX_", 0) != 0) {
        continue;
      }

      const double flux_value = flux_variables[reaction_index]->solution_value();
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

  append_fba_debug_row(time, particle.particle_id, particle.cell_type, particle.a_in, particle.a_out,
                       glucose_cap, objective_value, objective_value, flux_by_id);

  return {static_cast<Real>(objective_value), static_cast<Real>(glucose_exchange)};
#else
  amrex::Abort("BMX was built without OR-Tools support but use_fba_growth is enabled");
#endif
#endif
}
}
