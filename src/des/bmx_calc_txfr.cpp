//
//     Copyright (c) 2013 Battelle Memorial Institute
//     Licensed under modified BSD License. A copy of this license can be found
//     in the LICENSE file in the top level directory of this distribution.
//
#include <bmx.H>
#include <bmx_deposition_K.H>
#include <bmx_interp_K.H>
#include <bmx_fluid_parms.H>
#include <bmx_fba.H>
#include <AMReX_AmrParticles.H>
#include <AMReX_MultiFabUtil.H>

#ifdef NEW_CHEM
#include <bmx_chem.H>
#include <bmx_chem_K.H>
#endif

/**
 * @brief this function transfers data from particles to the continuum chemical
 * species fields defined on the AMR grid
 */
void
bmx::bmx_calc_txfr_fluid (Real /*time*/, Real /*dt*/)
{
  BMXChemistry *bmxchem = BMXChemistry::instance();
  int inc_start = bmxchem->getIntData(intIdx::first_real_inc);
  int start_part_comp = realIdx::first_data + inc_start;
  int start_mesh_comp = 0;
  int        num_comp = FLUID::nchem_species;

  // Initialize to zero because the deposition routine will only change values
  // where there are particles (note this is the default)
  bool zero_out_input = true;

  // Here we don't divide the quantity on the mesh after deposition
  // (note the default is true)
  bool vol_weight     = false;

  if (bmx::m_cnc_deposition_scheme == DepositionScheme::one_to_one) {

     ParticleToMesh(*pc,get_X_rhs(),0,finest_level,
                    OneToOneDeposition{start_part_comp,start_mesh_comp,num_comp},
                    zero_out_input, vol_weight);

  } else if (bmx::m_cnc_deposition_scheme == DepositionScheme::trilinear) {

     ParticleToMesh(*pc,get_X_rhs(),0,finest_level,
                    TrilinearDeposition{start_part_comp,start_mesh_comp,num_comp},
                    zero_out_input, vol_weight);

#if 0
  } else if (bmx::m_cnc_deposition_scheme == DepositionScheme::square_dpvm) {

    ParticleToMesh(*pc,get_X_rhsvf(),0,finest_level,DPVMSquareDeposition());

  } else if (bmx::m_cnc_deposition_scheme == DepositionScheme::true_dpvm) {

    ParticleToMesh(*pc,get_X_rhsvf(),0,finest_level,TrueDPVMDeposition());

  } else if (bmx::m_cnc_deposition_scheme == DepositionScheme::centroid) {

    ParticleToMesh(*pc,get_X_rhsvf(),0,finest_level,CentroidDeposition());
#endif

  } else {
    amrex::Abort("Don't know this deposition_scheme for concentrations!");
  }
}

/**
 * @brief clamp X_rhs sinks so that no grid cell gives up more glucose
 * (species A) than it currently contains, and collect the FBA
 * mass-accounting sums used by the mass-balance ledger. A no-op unless
 * use_fba_growth is set.
 *
 * Must be called after bmx_calc_txfr_fluid (fresh deposition) and before
 * bmx_calc_volume_fraction: bmx_calc_volume_fraction rescales X_k by
 * vf_o/vf_n, which preserves moles, so clamping X_rhs (moles) against the
 * pre-rescale inventory X_k*vf_n*grid_vol is the correct available mass.
 *
 * Also zeroes the averaged-down copy of the fine-level deposit that AMReX's
 * multi-level ParticleToMesh leaves in coarse cells covered by finer grids
 * (see the comment at the zeroing block below).
 */
void
bmx::bmx_limit_chem_rhs (Real /*dt*/)
{
  if (!BMXChemistry::use_fba_growth) return;

  // Net signed FBA transfer carried by the particles this step (positive =
  // net uptake from the medium). Collected here, BEFORE the DEM step:
  // split/fusion events during DEM evolution would otherwise double-count
  // particles. Glucose and NH4 (the two FBA-coupled mesh species) are
  // accounted separately.
  m_fba_step_uptake_mol = pc->computeParticleSum(realIdx::fba_dglucose);
  m_fba_cum_uptake_mol += m_fba_step_uptake_mol;
  m_fba_step_uptake_nh4_mol = pc->computeParticleSum(realIdx::fba_dnh4);
  m_fba_cum_uptake_nh4_mol += m_fba_step_uptake_nh4_mol;

  Real applied_sink_mol = 0.0; // per-rank partial
  Real applied_sink_nh4_mol = 0.0; // per-rank partial

  for (int lev = 0; lev <= finest_level; lev++) {
    Real grid_vol = (geom[lev].CellSize(0))*(geom[lev].CellSize(1))*(geom[lev].CellSize(2));
    auto& ld = *m_leveldata[lev];

    // AMReX's multi-level ParticleToMesh leaves an averaged-down copy of the
    // fine-level deposit in the coarse cells covered by the finer grids
    // (sum_fine_to_coarse applies amrex_avgdown, which divides by
    // refRatio^3). bmx_evolve_fluid overwrites those cells' X_k with the
    // averaged fine solution immediately after applying X_rhs, so the copy is
    // a transient double-count of the same physical transfer. Zero it here:
    // the fine level owns the uptake in its own region, and this keeps the
    // applied-sink sum exactly consistent with the fine-masked inventory sum
    // (volWgtSum) used by the mass-balance ledger.
    if (lev < finest_level) {
      const iMultiFab covered = amrex::makeFineMask(ld.X_rhs->boxArray(),
                                                    ld.X_rhs->DistributionMap(),
                                                    m_leveldata[lev+1]->X_k->boxArray(),
                                                    refRatio(lev), 0, 1);
      for (MFIter mfi(*ld.X_rhs, TilingIfNotGPU()); mfi.isValid(); ++mfi) {
        const Box& bx = mfi.tilebox();
        Array4<Real      > const& X_rhs_arr = ld.X_rhs->array(mfi);
        Array4<int const > const& cover_arr = covered.const_array(mfi);

        ParallelFor(bx, ld.X_rhs->nComp(),
          [=] AMREX_GPU_DEVICE (int i, int j, int k, int n) noexcept
          {
            if (cover_arr(i,j,k) == 1) X_rhs_arr(i,j,k,n) = Real(0.0);
          });
      }
    }

    for (MFIter mfi(*ld.X_rhs, TilingIfNotGPU()); mfi.isValid(); ++mfi) {
      const Box& bx = mfi.tilebox();
      Array4<Real      > const& X_rhs_arr = ld.X_rhs->array(mfi);
      Array4<Real const> const&  X_k_arr  = ld.X_k->const_array(mfi);
      Array4<Real const> const&   vf_arr  = ld.vf_n->const_array(mfi);

      // Clamp sinks in place: a cell may lose at most 99.9% of the moles
      // of an FBA-coupled species (glucose, mesh slot 0; NH4, mesh slot
      // NUM_CHEM_COMPONENTS-1) it currently contains (the margin avoids
      // negative X_k from roundoff in the subsequent add-back). Secretion
      // sources (positive X_rhs) pass through unclamped. The other mesh
      // components (B/C/D/E) are driven by the ABC network, not the FBA
      // exchange, and are left alone.
      ParallelFor(bx, [=] AMREX_GPU_DEVICE (int i, int j, int k) noexcept
      {
        for (int cn = 0; cn < 2; ++cn) {
          const int n = (cn == 0) ? 0 : (NUM_CHEM_COMPONENTS - 1);
          const Real rhs = X_rhs_arr(i,j,k,n);
          if (rhs < 0.0) {
            const Real available = X_k_arr(i,j,k,n) * vf_arr(i,j,k) * grid_vol;
            const Real bound = -Real(0.999) * available;
            if (rhs < bound) X_rhs_arr(i,j,k,n) = bound;
          }
        }
      });
    }

    // Magnitude of the (possibly clamped) sinks applied on this level
    applied_sink_mol += amrex::ReduceSum(*ld.X_rhs, 0,
      [] AMREX_GPU_HOST_DEVICE (Box const& l_bx,
                                Array4<Real const> const& rhs_a) -> Real
      {
        Real s = Real(0.0);
        amrex::Loop(l_bx, [rhs_a,&s] (int i, int j, int k) noexcept
        {
          const Real rhs = rhs_a(i,j,k,0);
          if (rhs < Real(0.0)) s -= rhs;
        });
        return s;
      });
    // NOTE: the second ReduceSum argument is the GHOST-CELL width, not a
    // component (the component is selected inside the lambda below). With
    // X_rhs allocated at nghost = 1, any value > 1 here reads past the fab
    // allocation. Keep 0: the applied sink is defined on valid cells (the
    // covered-mask zeroing above already prevents fine/coarse double count).
    applied_sink_nh4_mol += amrex::ReduceSum(*ld.X_rhs, 0,
      [] AMREX_GPU_HOST_DEVICE (Box const& l_bx,
                                Array4<Real const> const& rhs_a) -> Real
      {
        Real s = Real(0.0);
        amrex::Loop(l_bx, [rhs_a,&s] (int i, int j, int k) noexcept
        {
          const Real rhs = rhs_a(i,j,k,NUM_CHEM_COMPONENTS - 1);
          if (rhs < Real(0.0)) s -= rhs;
        });
        return s;
      });
  }

  ParallelDescriptor::ReduceRealSum(applied_sink_mol);
  m_step_applied_sink_mol = applied_sink_mol;
  m_cum_applied_sink_mol += applied_sink_mol;
  ParallelDescriptor::ReduceRealSum(applied_sink_nh4_mol);
  m_step_applied_sink_nh4_mol = applied_sink_nh4_mol;
  m_cum_applied_sink_nh4_mol += applied_sink_nh4_mol;
}

/**
 * @brief this function interpolates fluid chem_species onto particle locations
 */
void
bmx::bmx_calc_txfr_particle (Real time, Real dt)
{
  using BMXParIter = BMXParticleContainer::BMXParIter;

#ifdef NEW_CHEM
  BMXChemistry *bmxchem = BMXChemistry::instance();
  amrex::Gpu::DeviceVector<Real> chempar_vec;
  bmxchem->getChemParams(chempar_vec);
  Real *chempar = &chempar_vec[0];
#endif
  //
  BL_PROFILE("bmx::bmx_calc_txfr_particle()");

  bmx_set_chem_species_bcs(time, get_X_k(), get_D_k());

  long nparticles = 0;
  for (int lev = 0; lev <= finest_level; lev++)
  {
    Box domain(geom[lev].Domain());

    bool OnSameGrids = ( (dmap[lev] == (pc->ParticleDistributionMap(lev))) &&
                         (grids[lev].CellEqual(pc->ParticleBoxArray(lev))) );

    nparticles += pc->NumberOfParticlesAtLevel(lev);

    // Pointer to Multifab for interpolation
    MultiFab* interp_ptr;

    // Pointer to Multifab for volume fraction
    MultiFab* interp_vptr;

    // Create Multifab with number of particles in grid cell
    MultiFab temp_npart(grids[lev], dmap[lev], 1, 0);
    temp_npart.setVal(0);
    pc->Increment(temp_npart, lev);
    MultiFab* interp_nptr;

    BL_PROFILE_REGION_START("bmx::bmx_calc_txfr_particle::Gradient");
    BL_PROFILE("bmx::bmx_calc_txfr_particle::Gradient");
    // Follow npart to add gradient data
    MultiFab temp_gx(grids[lev], dmap[lev], FLUID::nchem_species, 1);
    MultiFab temp_gy(grids[lev], dmap[lev], FLUID::nchem_species, 1);
    MultiFab temp_gz(grids[lev], dmap[lev], FLUID::nchem_species, 1);
    compute_grad_X(lev,time,temp_gx,temp_gy,temp_gz);
    // amrex::Print() << "NORM OF GX: " << temp_gx.norm0() << std::endl;
    // amrex::Print() << "NORM OF GY: " << temp_gy.norm0() << std::endl;
    // amrex::Print() << "NORM OF GZ: " << temp_gz.norm0() << std::endl;
    MultiFab* interp_gxptr;
    MultiFab* interp_gyptr;
    MultiFab* interp_gzptr;


#ifdef NEW_CHEM
    const int interp_ng    = 1;    // Only one layer needed for interpolation
    //const int interp_ncomp = bmxchem->getIntData(intIdx::num_reals);
    const int interp_ncomp = NUM_CHEM_COMPONENTS;

    if (m_leveldata[lev]->X_k->nComp() != interp_ncomp)
      amrex::Abort("We are not interpolating the right"
          " number of components in calc_txfr_particle");
#endif

    if (OnSameGrids)
    {
      // Store X_k for interpolation
      interp_ptr = new MultiFab(grids[lev], dmap[lev], interp_ncomp, interp_ng, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_ptr,*m_leveldata[lev]->X_k, 0, 0,
                      m_leveldata[lev]->X_k->nComp(), interp_ng);
      interp_ptr->FillBoundary(geom[lev].periodicity());

      // Store vf_n for interpolation
      interp_vptr = new MultiFab(grids[lev], dmap[lev], 1, 1, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_vptr,*m_leveldata[lev]->vf_n, 0, 0,
                      m_leveldata[lev]->vf_n->nComp(), 1);
      interp_vptr->FillBoundary(geom[lev].periodicity());

      // Store n_part for interpolation
      interp_nptr = new MultiFab(grids[lev], dmap[lev], 1, 1, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_nptr,temp_npart, 0, 0, temp_npart.nComp(), 0);
      interp_nptr->FillBoundary(geom[lev].periodicity());

      // Store gx for interpolation
      interp_gxptr = new MultiFab(grids[lev], dmap[lev], interp_ncomp, interp_ng, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_gxptr,temp_gx, 0, 0, temp_gx.nComp(), interp_ng);
      interp_gxptr->FillBoundary(geom[lev].periodicity());

      // Store gy for interpolation
      interp_gyptr = new MultiFab(grids[lev], dmap[lev], interp_ncomp, interp_ng, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_gyptr,temp_gy, 0, 0, temp_gy.nComp(), interp_ng);
      interp_gyptr->FillBoundary(geom[lev].periodicity());

      // Store gz for interpolation
      interp_gzptr = new MultiFab(grids[lev], dmap[lev], interp_ncomp, interp_ng, MFInfo());

      // Copy 
      MultiFab::Copy(*interp_gzptr,temp_gz, 0, 0, temp_gz.nComp(), interp_ng);
      interp_gzptr->FillBoundary(geom[lev].periodicity());

    }
    else
    {
      const BoxArray&            pba = pc->ParticleBoxArray(lev);
      const DistributionMapping& pdm = pc->ParticleDistributionMap(lev);

      // Store X_k for interpolation
      interp_ptr = new MultiFab(pba, pdm, interp_ncomp, interp_ng, MFInfo());

      // Copy 
      interp_ptr->ParallelCopy(*m_leveldata[lev]->X_k, 0, 0,
                                m_leveldata[lev]->X_k->nComp(),
                                interp_ng, interp_ng);

      interp_ptr->FillBoundary(geom[lev].periodicity());

      // Store vf_n for interpolation
      interp_vptr = new MultiFab(pba, pdm, 1, 1, MFInfo());

      // Copy 
      interp_vptr->ParallelCopy(*m_leveldata[lev]->vf_n, 0, 0,
                                m_leveldata[lev]->vf_n->nComp(),
                                1, 1);

      interp_vptr->FillBoundary(geom[lev].periodicity());

      // Store n_part for interpolation
      interp_nptr = new MultiFab(pba, pdm, 1, 1, MFInfo());

      // Copy 
      interp_nptr->ParallelCopy(temp_npart, 0, 0,
                                temp_npart.nComp(),
                                1, 1);

      interp_nptr->FillBoundary(geom[lev].periodicity());

      // Gradient gx,gy,gz for interpolation
      interp_gxptr = new MultiFab(pba, pdm, interp_ncomp, interp_ng, MFInfo());
      interp_gyptr = new MultiFab(pba, pdm, interp_ncomp, interp_ng, MFInfo());
      interp_gzptr = new MultiFab(pba, pdm, interp_ncomp, interp_ng, MFInfo());

      // Copy 
      interp_gxptr->ParallelCopy(temp_gx, 0, 0,
                                temp_gx.nComp(), interp_ng, interp_ng);
      interp_gyptr->ParallelCopy(temp_gy, 0, 0,
                                temp_gy.nComp(), interp_ng, interp_ng);
      interp_gzptr->ParallelCopy(temp_gz, 0, 0,
                                temp_gz.nComp(), interp_ng, interp_ng);

      interp_gxptr->FillBoundary(geom[lev].periodicity());
      interp_gyptr->FillBoundary(geom[lev].periodicity());
      interp_gzptr->FillBoundary(geom[lev].periodicity());
    }
    BL_PROFILE_REGION_STOP("bmx::bmx_calc_txfr_particle::Gradient");

    BL_PROFILE_REGION_START("bmx::bmx_calc_txfr_particle::Particles");
    BL_PROFILE("bmx::bmx_calc_txfr_particle::Particles");
#ifdef _OPENMP
#pragma omp parallel if (Gpu::notInLaunchRegion())
#endif
    {
      const auto dx_array  = geom[lev].CellSizeArray();
      const auto dxi_array = geom[lev].InvCellSizeArray();
      const auto plo_array = geom[lev].ProbLoArray();

      const amrex::RealVect  dx( dx_array[0],  dx_array[1],  dx_array[2]);
      const amrex::RealVect dxi(dxi_array[0], dxi_array[1], dxi_array[2]);
      const amrex::RealVect plo(plo_array[0], plo_array[1], plo_array[2]);

      Real grid_vol = dx[0]*dx[1]*dx[2];

      if (m_verbose != 0) {
        for (BMXParIter pti(*pc, lev); pti.isValid(); ++pti)
        {
          auto& particles = pti.GetArrayOfStructs();
          BMXParticleContainer::ParticleType* pstruct = particles().dataPtr();

          const int np = particles.size();

          for (int pid=0; pid<np; pid++) {
              // Local array storing interpolated values

              BMXParticleContainer::ParticleType& p = pstruct[pid];
              Real *cell_par = &p.rdata(0);
              Real *p_vals = &p.rdata(realIdx::first_data);
              bmxchem->printCellConcentrations((int)p.id(), p_vals, cell_par);
          }
        }
      }

      for (BMXParIter pti(*pc, lev); pti.isValid(); ++pti)
      {
        auto& particles = pti.GetArrayOfStructs();
        BMXParticleContainer::ParticleType* pstruct = particles().dataPtr();

        const int np = particles.size();

        const auto& interp_array = interp_ptr->array(pti);

        const auto& interp_varray = interp_vptr->array(pti);

        const auto& interp_narray = interp_nptr->array(pti);

        const auto& interp_gxarray = interp_gxptr->array(pti);
        const auto& interp_gyarray = interp_gyptr->array(pti);
        const auto& interp_gzarray = interp_gzptr->array(pti);
        
        /* Add interp_garray for gradients */

        int l_cnc_deposition_scheme = 0;
        if (bmx::m_cnc_deposition_scheme == DepositionScheme::one_to_one) 
             l_cnc_deposition_scheme = 0;
        else if (bmx::m_cnc_deposition_scheme == DepositionScheme::trilinear) 
             l_cnc_deposition_scheme = 1;
        else 
           amrex::Abort("Dont know this deposition scheme in calc_txfr_particle");

        int l_vf_deposition_scheme = 0;
        if (bmx::m_vf_deposition_scheme == DepositionScheme::one_to_one) 
             l_vf_deposition_scheme = 0;
        else if (bmx::m_vf_deposition_scheme == DepositionScheme::trilinear) 
             l_vf_deposition_scheme = 1;
        else 
           amrex::Abort("Dont know this deposition scheme in calc_txfr_particle");

#ifdef NEW_CHEM
        const bool use_fba_growth = BMXChemistry::use_fba_growth;
        // NH4 couples to the mesh only when its uptake law is active; with
        // law = none the LP's native NH4 exchange is still REPORTED (see
        // FbaResult) but nothing is deposited.
        const bool nh4_coupled = !BMXChemistry::fba_nh4_uptake_none;
        if (use_fba_growth && np > 0) {
          Gpu::DeviceVector<BMXFBA::ParticleInput> inputs(np);
          auto* input = inputs.data();
          amrex::ParallelFor(np, [=] AMREX_GPU_DEVICE (int pid) noexcept {
            const auto& particle = pstruct[pid];
            // Local concentrations at the particle: glucose is mesh slot 0,
            // NH4 the last slot (NUM_CHEM_COMPONENTS-1). The interp helpers
            // always start at component 0, so interpolate the whole block
            // once and pick both values out (byte-identical per-component
            // arithmetic to interpolating slot 0 alone).
            Real cnc_out[NUM_CHEM_COMPONENTS];
            if (l_cnc_deposition_scheme == 0) {
              one_to_one_interp(particle.pos(), cnc_out, interp_array, plo, dxi,
                                NUM_CHEM_COMPONENTS);
            } else {
              trilinear_interp(particle.pos(), cnc_out, interp_array, plo, dxi,
                               NUM_CHEM_COMPONENTS);
            }
            input[pid] = {particle.rdata(realIdx::area), particle.rdata(realIdx::vol),
                          particle.rdata(realIdx::first_data), cnc_out[0],
                          cnc_out[NUM_CHEM_COMPONENTS - 1],
                          particle.idata(intIdx::cell_type), particle.idata(intIdx::id)};
          });
          Gpu::HostVector<BMXFBA::ParticleInput> host_inputs(np);
          Gpu::copy(Gpu::deviceToHost, inputs.begin(), inputs.end(), host_inputs.begin());
          Gpu::HostVector<BMXFBA::FbaResult> host_results(np);
          Gpu::HostVector<Real> host_moles(np);
          Gpu::HostVector<Real> host_moles_nh4(np);
          for (int pid = 0; pid < np; ++pid) {
            host_results[pid] = BMXFBA::compute_fba_growth(host_inputs[pid], time, dt);
            // Convert the signed specific exchange (mmol/gDW/hr, positive =
            // uptake) into SIGNED moles removed from the medium over this
            // step: mmol -> mol (1e-3), times cell dry mass (gDW), times
            // step length in hours. Negative values (secretion) return
            // the metabolite to the medium. NH4 moles are zero unless the
            // NH4 uptake law is active.
            const Real mass_gdw = host_inputs[pid].volume * BMXChemistry::fba_gdw_density;
            host_moles[pid] = host_results[pid].glucose_exchange_mmol_gdw_hr
                              * Real(1.0e-3) * mass_gdw * (dt / Real(3600.0));
            host_moles_nh4[pid] = nh4_coupled
              ? host_results[pid].nh4_exchange_mmol_gdw_hr
                * Real(1.0e-3) * mass_gdw * (dt / Real(3600.0))
              : Real(0.0);
            if (BMXChemistry::fba_debug) {
              amrex::Print() << "FBA mu particle " << host_inputs[pid].particle_id
                             << " cell_type " << host_inputs[pid].cell_type
                             << " mu_hr " << host_results[pid].mu_hr
                             << " glucose_exchange " << host_results[pid].glucose_exchange_mmol_gdw_hr
                             << " dglucose_mol " << host_moles[pid]
                             << " nh4_exchange " << host_results[pid].nh4_exchange_mmol_gdw_hr
                             << " dnh4_mol " << host_moles_nh4[pid] << std::endl;
            }
          }
          Gpu::DeviceVector<BMXFBA::FbaResult> results(np);
          Gpu::DeviceVector<Real> moles(np);
          Gpu::DeviceVector<Real> moles_nh4(np);
          Gpu::copy(Gpu::hostToDevice, host_results.begin(), host_results.end(), results.begin());
          Gpu::copy(Gpu::hostToDevice, host_moles.begin(), host_moles.end(), moles.begin());
          Gpu::copy(Gpu::hostToDevice, host_moles_nh4.begin(), host_moles_nh4.end(), moles_nh4.begin());
          const BMXFBA::FbaResult* rate = results.data();
          const Real* dmoles = moles.data();
          const Real* dmoles_nh4 = moles_nh4.data();
          amrex::ParallelFor(np, [=] AMREX_GPU_DEVICE (int pid) noexcept {
            pstruct[pid].rdata(realIdx::fba_mu) = rate[pid].mu_hr;
            pstruct[pid].rdata(realIdx::fba_glucose_exchange_flux) = rate[pid].glucose_exchange_mmol_gdw_hr;
            pstruct[pid].rdata(realIdx::fba_dglucose) = dmoles[pid];
            pstruct[pid].rdata(realIdx::fba_nh4_exchange_flux) = rate[pid].nh4_exchange_mmol_gdw_hr;
            pstruct[pid].rdata(realIdx::fba_dnh4) = dmoles_nh4[pid];
          });
          Gpu::streamSynchronize();
        }
#endif

        int nloop = m_nloop;
        amrex::ParallelFor(np,
            [pstruct,interp_array,interp_varray,interp_narray,plo,dxi,grid_vol,dt,
             nloop,chempar,use_fba_growth,l_cnc_deposition_scheme,l_vf_deposition_scheme,interp_gxarray,
            interp_gyarray,interp_gzarray]
            AMREX_GPU_DEVICE (int pid) noexcept
              {
#if 0
              std::printf("chempar[0]: %f\n",chempar[0]);
              std::printf("chempar[1]: %f\n",chempar[1]);
              std::printf("chempar[2]: %f\n",chempar[2]);
              std::printf("chempar[3]: %f\n",chempar[3]);
              std::printf("chempar[4]: %f\n",chempar[4]);
              std::printf("chempar[5]: %f\n",chempar[5]);
              std::printf("chempar[6]: %f\n",chempar[6]);
              std::printf("chempar[7]: %f\n",chempar[7]);
              std::printf("chempar[8]: %f\n",chempar[8]);
              std::printf("chempar[9]: %f\n",chempar[9]);
              std::printf("chempar[10]: %f\n",chempar[10]);
              std::printf("chempar[11]: %f\n",chempar[11]);
              std::printf("chempar[12]: %f\n",chempar[12]);
              std::printf("chempar[13]: %f\n",chempar[13]);
              std::printf("chempar[14]: %f\n",chempar[14]);
              std::printf("chempar[15]: %f\n",chempar[15]);
              std::printf("chempar[16]: %f\n",chempar[16]);
              std::printf("chempar[17]: %f\n",chempar[17]);
              std::printf("chempar[18]: %f\n",chempar[18]);
              std::printf("chempar[19]: %f\n",chempar[19]);
              std::printf("chempar[20]: %f\n",chempar[20]);
#endif
              // Local array storing interpolated values
              GpuArray<Real, interp_ncomp> interp_loc;

              // Array storing volume fraction
              GpuArray<Real, 1> interp_vloc;

              // Array storing number of particles
              GpuArray<Real, 1> interp_nloc;

              // Arrays storing chemical gradient
              GpuArray<Real, 1> interp_gxloc;
              GpuArray<Real, 1> interp_gyloc;
              GpuArray<Real, 1> interp_gzloc;

              BMXParticleContainer::ParticleType& p = pstruct[pid];

              if (l_cnc_deposition_scheme == 0)
              {
                  one_to_one_interp(p.pos(), &interp_loc[0],
                                    interp_array, plo, dxi, interp_ncomp);
              }
              else if (l_cnc_deposition_scheme == 1)
              {
                  trilinear_interp(p.pos(), &interp_loc[0],
                                   interp_array, plo, dxi, interp_ncomp);
              }
              if (l_vf_deposition_scheme == 0)
              {
                  one_to_one_interp(p.pos(), &interp_vloc[0],
                                    interp_varray, plo, dxi, 1);
              }
              else if (l_vf_deposition_scheme == 1)
              {
                  trilinear_interp(p.pos(), &interp_vloc[0],
                                   interp_varray, plo, dxi, 1);
              }
              one_to_one_interp(p.pos(), &interp_nloc[0],
                  interp_narray, plo, dxi, 1);
              one_to_one_interp(p.pos(), &interp_gxloc[0],
                  interp_gxarray, plo, dxi, 1);
              one_to_one_interp(p.pos(), &interp_gyloc[0],
                  interp_gyarray, plo, dxi, 1);
              one_to_one_interp(p.pos(), &interp_gzloc[0],
                  interp_gzarray, plo, dxi, 1);

#ifndef AMREX_USE_GPU
              //std::cout<<"Number of particles in grid cell: "<<interp_nloc[0]<<std::endl;
#endif
#ifdef NEW_CHEM
              Real *cell_par = &p.rdata(0);

              // Store chemical gradient data here. It will be used in particle
              // splitting routine
              cell_par[realIdx::gx] = interp_gxloc[0];
              cell_par[realIdx::gy] = interp_gyloc[0];
              cell_par[realIdx::gz] = interp_gzloc[0];

              Real *p_vals = &p.rdata(realIdx::first_data);
              int *cell_ipar = &p.idata(0);
              if (interp_nloc[0] == 0.0) amrex::Abort("Number of particles is Zero!");
#if 0
              printf("   fluid volume fraction    : %16.8e\n",interp_vloc[0]);
              printf("   grid cell volume         : %16.8e\n",grid_vol);
              printf("   number of particles/cell : %16.8f\n",interp_nloc[0]);
              printf("   fluid volume per particle: %16.8e\n",grid_vol*interp_vloc[0]/interp_nloc[0]);
              printf("   time increment           : %16.8e\n",dt);
#endif
              xferMeshToParticleAndUpdateChem(grid_vol*interp_vloc[0], interp_nloc[0], cell_par,
                                              &interp_loc[0], p_vals, dt, nloop, chempar, cell_ipar, use_fba_growth);
#endif
            });
      } // pti
    } // omp region
    BL_PROFILE_REGION_STOP("bmx::bmx_calc_txfr_particle::Particles");

    delete interp_ptr;
    delete interp_vptr;
    delete interp_nptr;
    delete interp_gxptr;
    delete interp_gyptr;
    delete interp_gzptr;

  } // lev
  amrex::Print() << "TOTAL PARTICLES "<<nparticles<<std::endl;
}
