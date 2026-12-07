//
//     Copyright (c) 2013 Battelle Memorial Institute
//     Licensed under modified BSD License. A copy of this license can be found
//     in the LICENSE file in the top level directory of this distribution.
//
#include <fstream>
#include <iomanip>

#include <bmx.H>
#include <bmx_chem.H>

/**
 * @brief write one row of the FBA mass-balance ledger (CSV).
 *
 * Columns:
 *   time                    [hr] time at the end of the step this row describes
 *   step                    step index (initial row is step 0)
 *   inventory_A_mol         volume-weighted glucose (species A) inventory on
 *                           the mesh, in moles
 *   step_uptake_raw_mol     signed net FBA transfer carried by the particles
 *                           this step (positive = net uptake from the medium)
 *   cum_uptake_raw_mol      cumulative sum of step_uptake_raw_mol
 *   step_applied_sink_mol   magnitude of the negative X_rhs deposits actually
 *                           applied to the mesh this step (after the
 *                           availability limiter, if it engaged)
 *   cum_applied_sink_mol    cumulative sum of step_applied_sink_mol
 *   inventory_N_mol         same as inventory_A_mol for NH4 (species N,
 *                           mesh slot 4)
 *   step_uptake_raw_N_mol   NH4 versions of the four columns above
 *   cum_uptake_raw_N_mol
 *   step_applied_sink_N_mol
 *   cum_applied_sink_N_mol
 *
 * With the limiter idle and no diffusive/BC fluxes of species A, the per-step
 * inventory change satisfies d(inventory_A_mol) ~= -step_applied_sink_mol
 * (and d(inventory_N_mol) ~= -step_applied_sink_N_mol for NH4).
 * If the limiter engages, applied < raw for that step.
 *
 * The cumulative counters are in-memory only: they reset on restart, where
 * the ledger file is also truncated. The per-step columns allow post-hoc
 * integration. volWgtSum is collective and runs on all ranks; only the IO
 * processor opens/writes the file.
 */
void
bmx::WriteFbaMassBalance (int nstep, Real time)
{
  const Real inventory_A = volWgtSum(get_X_k_const(), 0);
  const Real inventory_N = volWgtSum(get_X_k_const(), NUM_CHEM_COMPONENTS - 1);

  if (ParallelDescriptor::IOProcessor()) {
    std::ofstream ofs;
    if (!m_fba_ledger_header_written) {
      ofs.open(BMXChemistry::fba_ledger_file,
               std::ofstream::out | std::ofstream::trunc);
      ofs << "time,step,inventory_A_mol,step_uptake_raw_mol,"
             "cum_uptake_raw_mol,step_applied_sink_mol,cum_applied_sink_mol,"
             "inventory_N_mol,step_uptake_raw_N_mol,"
             "cum_uptake_raw_N_mol,step_applied_sink_N_mol,"
             "cum_applied_sink_N_mol\n";
      m_fba_ledger_header_written = true;
    } else {
      ofs.open(BMXChemistry::fba_ledger_file,
               std::ofstream::out | std::ofstream::app);
    }

    ofs << std::setprecision(12)
        << time << ","
        << nstep << ","
        << inventory_A << ","
        << m_fba_step_uptake_mol << ","
        << m_fba_cum_uptake_mol << ","
        << m_step_applied_sink_mol << ","
        << m_cum_applied_sink_mol << ","
        << inventory_N << ","
        << m_fba_step_uptake_nh4_mol << ","
        << m_fba_cum_uptake_nh4_mol << ","
        << m_step_applied_sink_nh4_mol << ","
        << m_cum_applied_sink_nh4_mol << "\n";
  }
}
