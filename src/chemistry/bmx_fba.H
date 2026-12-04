#ifndef BMX_FBA_H_
#define BMX_FBA_H_

#include <AMReX_REAL.H>
#include <string>

namespace BMXFBA
{
  using amrex::Real;

  void initialize_from_sbml(const std::string& sbml_file);
  const std::string& sbml_model_path();

  struct ParticleInput {
    Real area, volume, a_in, a_out;
    int cell_type, particle_id;
  };

  // Result of one per-particle FBA solve.
  //   mu_hr: biomass objective value (1/hr) for the particle's LP.
  //   glucose_exchange_mmol_gdw_hr: SIGNED specific glucose exchange with the
  //     medium (mmol/gDW/hr). Positive = net uptake from the medium,
  //     negative = net secretion back into the medium. This mirrors the LP
  //     flux convention for exchange reactions written "met -->": negative
  //     flux is uptake, positive is secretion, so the reported value is
  //     -(LP flux).
  struct FbaResult {
    Real mu_hr;
    Real glucose_exchange_mmol_gdw_hr;
  };

  FbaResult compute_fba_growth(const ParticleInput& particle, Real time);
}

#endif