//Maya ASCII 2018ff07 scene
//Name: scene.ma
requires maya "2018ff07";
requires -nodeType "aiStandardSurface" "mtoa" "2.0.1";
currentUnit -l millimeter -a radian -t film;
createNode transform -n "Cam";
	setAttr ".t" -type "double3" 0 0 100 ;
createNode camera -n "CamShape" -p "Cam";
	setAttr -k off ".v";
	setAttr ".fl" 50;
	setAttr ".cap" -type "double2" 1.41732 0.94488 ;
	setAttr ".ncp" 1;
	setAttr ".fcp" 1000;
createNode transform -n "Ortho";
createNode camera -n "OrthoShape" -p "Ortho";
	setAttr ".o" yes;
	setAttr ".ow" 20;
createNode transform -n "Sun";
	setAttr ".r" -type "double3" -1.5707963 0 0 ;
createNode directionalLight -n "SunShape" -p "Sun";
	setAttr ".in" 3;
createNode transform -n "Bulb";
	setAttr ".r" -type "double3" -1.5707963 0 0 ;
createNode pointLight -n "BulbShape" -p "Bulb";
	setAttr ".cl" -type "float3" 1 0.5 0.25 ;
createNode transform -n "Spot";
	setAttr ".r" -type "double3" -1.5707963 0 0 ;
createNode spotLight -n "SpotShape" -p "Spot";
	setAttr ".ca" 0.6981317;
	setAttr ".pa" 0.0872665;
createNode transform -n "Panel";
	setAttr ".r" -type "double3" -1.5707963 0 0 ;
createNode areaLight -n "PanelShape" -p "Panel";
createNode transform -n "Ambient";
	setAttr ".r" -type "double3" -1.5707963 0 0 ;
createNode ambientLight -n "AmbientShape" -p "Ambient";
	setAttr ".in" 0.5;
createNode transform -n "Multi";
	setAttr ".v" no;
createNode mesh -n "MultiShape" -p "Multi";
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
	setAttr -s 2 ".iog[0].og";
	setAttr ".iog[0].og[0].gcl" -type "componentList" 1 "f[0:2]";
	setAttr ".iog[0].og[1].gcl" -type "componentList" 2 "f[3]" "f[4:5]";
createNode transform -n "InstA";
	setAttr ".t" -type "double3" 10 0 0 ;
createNode transform -n "InstB";
	setAttr ".t" -type "double3" -10 0 0 ;
createNode mesh -n "InstShape" -p "InstA";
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
parent -s -nc -r -add "|InstA|InstShape" "InstB";
createNode blinn -n "Glossy";
	setAttr ".c" -type "float3" 0 0 1 ;
	setAttr ".ec" 0.2;
createNode shadingEngine -n "GlossySG";
createNode aiStandardSurface -n "Metal";
	setAttr ".base_color" -type "float3" 0.9 0.8 0.1 ;
	setAttr ".metalness" 1;
	setAttr ".specular_roughness" 0.3;
createNode shadingEngine -n "MetalSG";
createNode groupId -n "groupId1";
createNode groupId -n "groupId2";
connectAttr "Glossy.oc" "GlossySG.ss";
connectAttr "Metal.out" "MetalSG.ss";
connectAttr "groupId1.id" "MultiShape.iog.og[0].gid";
connectAttr "groupId2.id" "MultiShape.iog.og[1].gid";
connectAttr "MultiShape.iog.og[0]" "GlossySG.dsm" -na;
connectAttr "MultiShape.iog.og[1]" "MetalSG.dsm" -na;
connectAttr "|InstA|InstShape.iog" "MetalSG.dsm" -na;
