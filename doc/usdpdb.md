# Protein Data Bank support (`usdPDB`)

A `.pdb` (or `.ent`) file opens as a USD layer, alone or as a reference target.
The prims are plain `Points`, `BasisCurves` and `Xform`; there is no new schema.
mmCIF is not read yet. Build option: `LIGHTUSD_WITH_USDPDB` (on by default).

```sh
lusdpdb 1ubq.pdb -o 1ubq.usdc                                   # cartoon
lusdpdb 1crn.pdb -o 1crn.usda -style ballstick -complete        # with hydrogens
lusdrender 1ubq.pdb out.png -rtPreview                          # no conversion
lusdview --cuda --moving-curves --play md.usdc                  # plays the MODELs
```

## What is written

Units are Angstrom (`metersPerUnit = 1e-10`). The default prim is `/Molecule`.

| Prim | Contents |
|---|---|
| `Cartoon/{Coil,Helix,Strand}` | Catmull-Rom curves through the CA (or P) atoms: round tubes, and ribbons whose `normals` follow the C=O. Strands are smoothed and end in an arrow |
| `Polymer`, `Ligands`, `Water` | `Atoms` (Points, a quarter of the van der Waals radius) and `Bonds` (two half curves per bond, in the colours of its ends) |
| `SpaceFill/Atoms` | All atoms at their van der Waals radius |

Balls, sticks and coils play fastest: helices and strands are ribbons, which
`lusdview --moving-curves` can only follow with a new scene build per frame.

`-style` only sets `visibility`; all prims are always there. By default the
cartoon and the ligands show, or balls and sticks when there is no chain to
follow. Atoms carry the primvars `element`, `atomName`, `residueName`, `residue`,
`chain` and `bFactor`.

Each `MODEL` is a time sample of the points, one frame apart. The atoms and bonds
are those of the first model; models with other atoms are skipped with a warning.
Of alternate locations, the first one listed is used.

## What is computed

- **Bonds**: atoms closer than the sum of their covalent radii + 0.4 A, plus
  `CONECT`. Metals bond only by `CONECT`. Bond orders are not derived.
- **Folds**: from `HELIX` and `SHEET`. Without them, from backbone hydrogen bonds
  by the electrostatic energy of Kabsch and Sander (DSSP), below -0.5 kcal/mol.
  Only alpha helices and strands are assigned, not 3-10 or pi helices. Per
  residue this agrees with the records of 1CRN to 87%, of 1UBQ to 83% and of
  1L2Y (whose second helix is a 3-10 one) to 60%.
- **Missing atoms**, with `-complete` only: side chain atoms and hydrogens of the
  20 standard amino acids, from templates of common rotamers. They are then
  relaxed by steepest descent with Coulomb's law (dielectric 4r, CHARMM-like
  charges at pH 7), Lennard-Jones and springs for bonds, angles and rings.
  Atoms of the file never move. Computed ones have `primvars:computed = 1`.

The relaxation removes clashes and turns hydrogens toward acceptors. It is not a
force field for simulation, does not search rotamers, and does not fill missing
backbone or loops. A computed side chain is plausible, not measured.
