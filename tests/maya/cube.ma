//Maya ASCII 2018ff07 scene
//Name: cube.ma
requires maya "2018ff07";
currentUnit -l centimeter -a degree -t film;
fileInfo "application" "maya";
createNode transform -s -n "persp";
	setAttr ".t" -type "double3" 28 21 28 ;
createNode camera -s -n "perspShape" -p "persp";
	setAttr ".fl" 34.999999999999993;
createNode transform -n "Box";
	setAttr ".t" -type "double3" 1 2 3 ;
	setAttr ".r" -type "double3" 0 90 0 ;
	setAttr ".rp" -type "double3" 0 0.5 0 ;
	setAttr ".sp" -type "double3" 0 0.5 0 ;
createNode mesh -n "BoxShape" -p "Box";
	setAttr -k off ".v";
	setAttr ".uvst[0].uvsn" -type "string" "map1";
	setAttr -s 4 ".uvst[0].uvsp[0:3]" -type "float2" 0 0 1 0 1 1 0 1;
	setAttr ".uvst[1].uvsn" -type "string" "lightmap";
	setAttr -s 1 ".uvst[1].uvsp[0]" -type "float2" 0.5 0.5;
	setAttr ".cuvs" -type "string" "map1";
	setAttr -s 8 ".vt[0:7]" -0.5 -0.5 0.5 0.5 -0.5 0.5 -0.5 0.5 0.5 0.5 0.5 0.5 -0.5 0.5 -0.5 0.5 0.5 -0.5 -0.5 -0.5 -0.5 0.5 -0.5 -0.5;
	setAttr -s 12 ".ed[0:11]" 0 1 0 1 3 0 3 2 0 2 0 0 3 5 0 5 4 0 4 2 0 5 7 0 7 6 0 6 4 0 7 1 0 0 6 0;
	setAttr -s 6 -ch 24 ".fc[0:3]" -type "polyFaces" 
		f 4 0 1 2 3
		mu 0 4 0 1 2 3
		mu 1 4 0 0 0 0
		f 4 -3 4 5 6
		mu 0 4 0 1 2 3
		f 4 -6 7 8 9
		mu 0 4 0 1 2 3
		f 4 -9 10 -1 11
		mu 0 4 0 1 2 3;
	setAttr ".fc[4:5]"
		f 4 -11 -8 -5 -2
		mu 0 4 0 1 2 3
		f 4 -12 -4 -7 -10
		mu 0 4 0 1 2 3;
	setAttr ".pt[0]" -type "float3" 0 0 0.25;
	setAttr ".cd" -type "dataPolyComponent" Index_Data Edge 4 2 2.5 4 2.5 5 2.5 6 2.5 ;
	setAttr ".cvd" -type "dataPolyComponent" Index_Data Vertex 1 0 5 ;
	setAttr ".dsm" 2;
createNode transform -n "Child" -p "Box";
	setAttr ".t" -type "double3" 0 1 0 ;
createNode lambert -n "Red";
	setAttr ".c" -type "float3" 1 0 0 ;
createNode shadingEngine -n "RedSG";
	setAttr ".ihi" 0;
	setAttr ".ro" yes;
createNode file -n "file1";
	setAttr ".ftn" -type "string" "sourceimages/missing_red.png";
connectAttr "file1.oc" "Red.c";
connectAttr "Red.oc" "RedSG.ss";
connectAttr "BoxShape.iog" "RedSG.dsm" -na;
// End of cube.ma
