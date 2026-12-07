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
    Real area, volume, a_in, a_out, n_out;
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
  //   nh4_exchange_mmol_gdw_hr: same convention for NH4+. The LP always
  //     produces it at its effective bound (native when the NH4 uptake law
  //     is "none"); the CALLER couples it to the mesh (fba_dnh4) only when
  //     the law is active.
  struct FbaResult {
    Real mu_hr;
    Real glucose_exchange_mmol_gdw_hr;
    Real nh4_exchange_mmol_gdw_hr;
  };

  FbaResult compute_fba_growth(const ParticleInput& particle, Real time, Real dt);

  // Write one long-format row per exchange reaction with nonzero net
  // exchange this interval to BMXChemistry::fba_flux_file:
  //   time,step,reaction_id,step_mol,cum_mol[,cum_uM]
  // step_mol/cum_mol are particle-summed signed moles exchanged with the
  // medium (positive = net secretion into the medium, negative = net
  // uptake). cum_uM is appended only when chem_species.fba_medium_volume_cm3
  // > 0 (nominal medium volume in cm3; 1 mol/cm3 = 1e9 µM). Must be called
  // by all ranks (collective reduction); only the IOProcessor writes.
  void write_exchange_fluxes(int nstep, Real time);
}

#endif