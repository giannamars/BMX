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

  Real compute_fba_growth_rate_hr(const ParticleInput& particle, Real time);
}

#endif
