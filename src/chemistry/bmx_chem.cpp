//
//     Copyright (c) 2013 Battelle Memorial Institute
//     Licensed under modified BSD License. A copy of this license can be found
//     in the LICENSE file in the top level directory of this distribution.
//
#include <stdio.h>
#include <string>
#include <bmx.H>
#include <bmx_fluid_parms.H>
#include <bmx_chem.H>
#include <bmx_fba.H>

amrex::Real BMXChemistry::k1 = 0.0;
amrex::Real BMXChemistry::k2 = 0.0;
amrex::Real BMXChemistry::k3 = 0.0;
amrex::Real BMXChemistry::k4 = 0.0;
amrex::Real BMXChemistry::k5 = 0.0;
amrex::Real BMXChemistry::k6 = 0.0;
amrex::Real BMXChemistry::k7 = 0.0;
amrex::Real BMXChemistry::kr1 = 0.0;
amrex::Real BMXChemistry::kr2 = 0.0;
amrex::Real BMXChemistry::kr3 = 0.0;
amrex::Real BMXChemistry::kr4 = 0.0;
amrex::Real BMXChemistry::kr5 = 0.0;
amrex::Real BMXChemistry::kr6 = 0.0;
amrex::Real BMXChemistry::kr7 = 0.0;
amrex::Real BMXChemistry::kg = 0.0;
amrex::Real BMXChemistry::kv = 0.0;
amrex::Real BMXChemistry::kb = 0.0;
amrex::Real BMXChemistry::kbv = 0.0;
amrex::Real BMXChemistry::mtA = 0.0;
amrex::Real BMXChemistry::mtB = 0.0;
amrex::Real BMXChemistry::mtC = 0.0;
amrex::Real BMXChemistry::bacteria_radius_max = 0.0;
amrex::Real BMXChemistry::radius_max = 0.0;
amrex::Real BMXChemistry::length_max = 0.0;
bool BMXChemistry::use_fba_growth = false;
bool BMXChemistry::fba_debug = false;
int BMXChemistry::fba_uptake_is_monod = 0;
bool BMXChemistry::fba_uptake_none = false;
amrex::Real BMXChemistry::fba_transfer_rate = 0.0;
amrex::Real BMXChemistry::fba_monod_K = 0.0;
amrex::Real BMXChemistry::fba_v_max = 0.0;
amrex::Real BMXChemistry::fba_glucose_uptake_bound = -1.0;
bool BMXChemistry::fba_nh4_uptake_none = true;
amrex::Real BMXChemistry::fba_nh4_transfer_rate = 0.0;
amrex::Real BMXChemistry::fba_nh4_uptake_bound = -1.0;
bool BMXChemistry::fba_parametric = true;
bool BMXChemistry::fba_force_solve = false;
bool BMXChemistry::fba_pfba = true;
amrex::Real BMXChemistry::fba_gdw_density = 1.0;
int BMXChemistry::fba_ledger_int = 1;
std::string BMXChemistry::fba_ledger_file = "fba_mass_balance.csv";
int BMXChemistry::fba_flux_int = 1;
std::string BMXChemistry::fba_flux_file = "fba_exchange_fluxes.csv";
amrex::Real BMXChemistry::fba_medium_volume_cm3 = 0.0;
amrex::Real BMXChemistry::p_overlap = 0.0;
amrex::Real BMXChemistry::fusion_prob= 0.0;
amrex::Real BMXChemistry::scale_inc= 0.001;
amrex::Real BMXChemistry::max_fusion_separation= 0.0;

int BMXChemistry::p_num_reals = 0;
int BMXChemistry::p_num_ints = 0;

BMXChemistry *BMXChemistry::p_instance = NULL;

/**
 * Retrieve instance of BMXChemistry object
 */
BMXChemistry* BMXChemistry::instance()
{
  if (p_instance == NULL) {
    p_instance = new BMXChemistry();
  }
  return p_instance;
}

/**
 * Constructor
 */
BMXChemistry::BMXChemistry()
{
  p_num_species = NUM_CHEM_COMPONENTS;
  p_num_ivals = 0;
  // 3*N covers concentrations + buffers + mesh increments; +4 for the FBA
  // coupling slots (glucose: fba_dglucose, fba_glucose_exchange_flux;
  // NH4: fba_dnh4, fba_nh4_exchange_flux). copyChildParameters copies
  // p_num_reals + realIdx::count - 1 reals, so split/fusion propagate the
  // new slots correctly.
  p_num_reals = 3*p_num_species + 4;
  p_num_ints = 0;
  p_inc_offset = 2*p_num_species;
  p_verbose = false;
  p_int_vals.push_back(p_num_species);
  p_int_vals.push_back(p_num_ivals);
  p_int_vals.push_back(p_num_reals);
  p_int_vals.push_back(p_num_ints);
  p_int_vals.push_back(p_inc_offset);
}

/**
 * Destructor
 */
BMXChemistry::~BMXChemistry()
{
  delete p_instance;
}

/**
 * Set values of particle integer data
 * @param ipar pointer to internal integer values for each particle
 */
void BMXChemistry::setIntegers(int *ipar)
{
  ipar[0] = p_num_species;
  ipar[1] = p_num_ivals;
  ipar[2] = p_num_reals;
  ipar[3] = p_num_ints;
  ipar[4] = p_inc_offset;
}

/**
 * Setup chemistry model by reading a parameter file (a file is not currently
 * being used but probably will be at some point).
 * @param file name of parameter file used by chemistry model
 */
void BMXChemistry::setParams(const char* /*file*/)
{
  ParmParse pp("chem_species");
  pp.get("k1",k1);
  pp.get("kr1",kr1);
  pp.get("k2",k2);
  pp.get("kr2",kr2);
  pp.get("k3",k3);
  pp.get("kr3",kr3);
  pp.get("k4",k4);
  pp.get("kr4",kr4);
  pp.get("k5",k5);
  pp.get("kr5",kr5);
  pp.get("k6",k6);
  pp.get("kr6",kr6);
  pp.get("k7",k7);
  pp.get("kr7",kr7);
  pp.get("kg",kg);
  pp.get("kv",kv);
  pp.get("kb",kb);
  pp.get("kbv",kbv);
  pp.query("use_fba_growth",use_fba_growth);
  pp.query("fba_debug",fba_debug);
  std::string fba_sbml_file;
  pp.query("fba_sbml_file", fba_sbml_file);

  // FBA-mesh coupling parameters. Only meaningful when use_fba_growth = 1.
  std::string fba_uptake_law = "linear";
  pp.query("fba_uptake_law", fba_uptake_law);
  fba_uptake_none = false;
  if (fba_uptake_law == "linear") {
    fba_uptake_is_monod = 0;
  } else if (fba_uptake_law == "monod") {
    fba_uptake_is_monod = 1;
  } else if (fba_uptake_law == "none") {
    // No kinetic cap: the LP glucose uptake bound is the SBML model's own
    // native bound; uptake emerges from the LP optimum and mesh availability.
    fba_uptake_none = true;
  } else {
    amrex::Abort("chem_species.fba_uptake_law must be \"linear\", \"monod\", or \"none\"");
  }

  // Linear law: membrane transfer rate in cm/s; default to the ABC k1 so the
  // cap matches the legacy exchange coefficient when unset.
  fba_transfer_rate = k1;
  pp.query("fba_transfer_rate", fba_transfer_rate);

  // Monod law: half-saturation (mol/cm3) and max specific uptake
  // (mmol/gDW/hr). Required when fba_uptake_law = monod.
  fba_monod_K = 0.0;
  pp.query("fba_monod_K", fba_monod_K);
  fba_v_max = 0.0;
  pp.query("fba_v_max", fba_v_max);
  if (fba_uptake_is_monod) {
    if (fba_monod_K <= 0.0) {
      amrex::Abort("chem_species.fba_monod_K must be set (> 0) when fba_uptake_law = monod");
    }
    if (fba_v_max <= 0.0) {
      amrex::Abort("chem_species.fba_v_max must be set (> 0) when fba_uptake_law = monod");
    }
  }

  // Cell dry mass density used to convert specific fluxes to moles.
  fba_gdw_density = 1.0;
  pp.query("fba_gdw_density", fba_gdw_density);

  // Optional override of the SBML model's native glucose exchange uptake
  // bound (mmol/gDW/hr, positive = uptake magnitude). Negative (default)
  // leaves the SBML native bound in place.
  pp.query("fba_glucose_uptake_bound", fba_glucose_uptake_bound);

  // NH4+ mesh coupling (mesh slot 4, species "F" relabeled "N"). Default
  // "none": the LP's NH4 exchange keeps its native SBML bound and nothing
  // is coupled to the mesh (bit-identical legacy behavior). "linear"
  // applies the same membrane-transfer law as glucose with its own rate.
  std::string fba_nh4_uptake_law = "none";
  pp.query("fba_nh4_uptake_law", fba_nh4_uptake_law);
  fba_nh4_uptake_none = true;
  if (fba_nh4_uptake_law == "linear") {
    fba_nh4_uptake_none = false;
    // No implicit inheritance from the glucose transfer rate: an active
    // NH4 law must state its own.
    fba_nh4_transfer_rate = 0.0;
    pp.query("fba_nh4_transfer_rate", fba_nh4_transfer_rate);
    if (fba_nh4_transfer_rate <= 0.0) {
      amrex::Abort("chem_species.fba_nh4_transfer_rate must be set (> 0) when fba_nh4_uptake_law = linear");
    }
  } else if (fba_nh4_uptake_law != "none") {
    amrex::Abort("chem_species.fba_nh4_uptake_law must be \"linear\" or \"none\"");
  }

  // Optional override of the SBML model's native NH4 exchange uptake bound
  // (mmol/gDW/hr, positive = uptake magnitude). Negative (default) leaves
  // the SBML native bound in place.
  pp.query("fba_nh4_uptake_bound", fba_nh4_uptake_bound);

  // Bounds-parametric LP cache flags (see bmx_fba.cpp FbaRegion notes).
  pp.query("fba_parametric", fba_parametric);
  pp.query("fba_force_solve", fba_force_solve);
  pp.query("fba_pfba", fba_pfba);

  // Mass-balance ledger cadence (steps; 0 disables) and output path.
  fba_ledger_int = 1;
  pp.query("fba_ledger_int", fba_ledger_int);
  fba_ledger_file = "fba_mass_balance.csv";
  pp.query("fba_ledger_file", fba_ledger_file);

  // Per-exchange-reaction flux ledger (cadence in steps; 0 disables) and
  // output path. fba_medium_volume_cm3 > 0 adds a cumulative-concentration
  // column in µM (nominal medium volume, cm3) for exometabolomics comparison.
  fba_flux_int = 1;
  pp.query("fba_flux_int", fba_flux_int);
  fba_flux_file = "fba_exchange_fluxes.csv";
  pp.query("fba_flux_file", fba_flux_file);
  fba_medium_volume_cm3 = 0.0;
  pp.query("fba_medium_volume_cm3", fba_medium_volume_cm3);

  if (use_fba_growth) {
    BMXFBA::initialize_from_sbml(fba_sbml_file);
  }
  mtA = 0.0;
  pp.query("mass_transfer_A",mtA);
  mtB = 0.0;
  pp.query("mass_transfer_B",mtB);
  mtC = 0.0;
  pp.query("mass_transfer_C",mtC);
  fusion_prob = 0.0;
  pp.query("fusion_probability",fusion_prob);
  max_fusion_separation = 5.0e-4;
  pp.query("max_fusion_separation",max_fusion_separation);
  p_overlap = 0.2;
  scale_inc = 0.001;
  pp.query("bond_scaling_increment",scale_inc);

  /* figure out cutoff for neighbor list */
  Real vol = SPECIES::max_vol;
  radius_max = SPECIES::max_rad;
  length_max = SPECIES::max_len;
  Real radius = pow((3.0*vol/(4.0*M_PI)),1.0/3.0);
  ParmParse ppF("cell_force");
  Real width;
  ppF.get("neighbor_width",width);
  // TODO: Come up with correct neighborhood value base on what types of cells
  //       are being simulated
  width = 1.1*(2.0*radius+width);
  DEM::neighborhood = width*width;
  ParmParse ppV("bmx");
  int verbose = 0;
  ppV.query("verbose",verbose);
  if (verbose != 0) {
    p_verbose = true;
  } else {
    p_verbose = false;
  }

}

/**
 * Return the number of Real and int variables
 * @param num_ints number of integer variables in cell model
 * @param num_reals number of Real variables in cell model
 * @param tot_ints total number of ints needed by BMXChemistry (may include
 *        utility data)
 * @param tot_reals total number of Reals needed by BMXChemistry (may include
 *        utility data)
 */
void BMXChemistry::getVarArraySizes(int *num_ints, int *num_reals, int *tot_ints, int *tot_reals)
{
  *num_reals = p_num_species;
  *num_ints = p_num_ivals;
  *tot_reals = p_num_reals;
  *tot_ints = p_num_ints;
}

/**
 * Print concentrations of chemical species in cell
 * @param id particle index
 * @param p_vals values of concentrations in particles
 * @param p_par values of particle parameters
 */
void BMXChemistry::printCellConcentrations(int id, Real *p_vals, Real *p_par)
{
  if (p_verbose) {
    printf("\n");
    printf("        Particle: %d\n",id);
    if (p_vals[0] < 0) {
      printf(" XXXX   Concentration A: %18.6e\n",p_vals[0]);
    } else {
      printf("        Concentration A: %18.6e\n",p_vals[0]);
    }
    if (p_vals[1] < 0) {
      printf(" XXXX   Concentration B: %18.6e\n",p_vals[1]);
    } else {
      printf("        Concentration B: %18.6e\n",p_vals[1]);
    }
    if (p_vals[2] < 0) {
      printf(" XXXX   Concentration C: %18.6e\n",p_vals[2]);
    } else {
      printf("        Concentration C: %18.6e\n",p_vals[2]);
    }
    if (p_vals[3] < 0) {
      printf(" XXXX   Concentration D: %18.6e\n",p_vals[3]);
    } else {
      printf("        Concentration D: %18.6e\n",p_vals[3]);
    }
    if (p_vals[4] < 0) {
      printf(" XXXX   Concentration E: %18.6e\n",p_vals[4]);
    } else {
      printf("        Concentration E: %18.6e\n",p_vals[4]);
    }
   // printf("        Concentration B: %18.6e\n",p_vals[1]);
   // printf("        Concentration C: %18.6e\n",p_vals[2]);
    printf("        Cell volume    : %18.6e\n",p_par[realIdx::vol]);
   // printf("        X velocity     : %18.6e\n",p_par[realIdx::velx]);
   // printf("        Y velocity     : %18.6e\n",p_par[realIdx::vely]);
   // printf("        Z velocity     : %18.6e\n",p_par[realIdx::velz]);
  }
}

/**
 * Return values that are also stored in particle idata fields
 * @param idx intIdx parameter representing index of desired value
 * @return integer value at index location
 */
int BMXChemistry::getIntData(int idx)
{
  return p_int_vals[idx];
}

/** Return the A membrane exchange rate coefficient */
amrex::Real BMXChemistry::getAExchangeRate() const
{
  return k1;
}

/**
 * Return a vector containing all chemical paramters needed to integrate
 * chemistry
 * @param chempar vector of parameters used in chemistry
 */
void BMXChemistry::getChemParams(amrex::Gpu::DeviceVector<Real> &chempar)
{
  chempar.clear();
  chempar.push_back(k1);
  chempar.push_back(k2);
  chempar.push_back(k3);
  chempar.push_back(k4);
  chempar.push_back(k5);                  // 5
  chempar.push_back(k6);
  chempar.push_back(k7);
  chempar.push_back(kr1);
  chempar.push_back(kr2);
  chempar.push_back(kr3);                 // 10
  chempar.push_back(kr4);
  chempar.push_back(kr5);
  chempar.push_back(kr6);
  chempar.push_back(kr7);
  chempar.push_back(kg);                  // 15
  chempar.push_back(kv);
  chempar.push_back(kb);
  chempar.push_back(kbv);
  chempar.push_back(bacteria_radius_max);
  chempar.push_back(radius_max);          // 20
  chempar.push_back(length_max);          // 21
}

/** Returen a vector containing exchange parameters
 * @return vector of exchange parameters
 */
amrex::Gpu::DeviceVector<Real> BMXChemistry::getExchangeParameters()
{
  amrex::Gpu::DeviceVector<Real> ret;
  ret.push_back(mtA);
  ret.push_back(mtB);
  ret.push_back(mtC);
  return ret;
}

/**
 * Return a vector containing parameters for segment fusion
 * @return vector of fusion parameters
 */
amrex::Gpu::DeviceVector<Real> BMXChemistry::getFusionParameters()
{
  amrex::Gpu::DeviceVector<Real> ret;
  ret.push_back(fusion_prob);
  ret.push_back(max_fusion_separation);
  ret.push_back(scale_inc);
  return ret;
}
