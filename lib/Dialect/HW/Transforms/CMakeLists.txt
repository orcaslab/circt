add_circt_dialect_library(CIRCTHWTransforms
  HWAggregatePortsToInt.cpp
  HWAggregateToComb.cpp
  HWConvertBitcasts.cpp
  HWDedup.cpp
  HWExpandArrayWrites.cpp
  HWBypassInnerSymbols.cpp
  HWIMDeadCodeElim.cpp
  HWParameterizeConstantPorts.cpp
  HWPrintInstanceGraph.cpp
  HWSpecialize.cpp
  PrintHWModuleGraph.cpp
  FlattenIO.cpp
  VerifyInnerRefNamespace.cpp
  FlattenModules.cpp
  HWVectorization.cpp

  DEPENDS
  CIRCTHWTransformsIncGen

  LINK_LIBS PUBLIC
  CIRCTHW
  CIRCTSV
  CIRCTSeq
  CIRCTSim
  CIRCTVerif
  CIRCTComb
  CIRCTSupport
  MLIRIR
  MLIRPass
  MLIRTransformUtils
)
