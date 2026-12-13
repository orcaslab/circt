include(SlangCompilerOptions)

add_circt_translation_library(CIRCTImportVerilog
  AssertionControl.cpp
  AssertionExpr.cpp
  CaptureAnalysis.cpp
  Expressions.cpp
  FormatStrings.cpp
  ScanStrings.cpp
  HierarchicalNames.cpp
  ImportVerilog.cpp
  InstanceDedup.cpp
  Statements.cpp
  Structure.cpp
  Types.cpp
  TimingControls.cpp

  DEPENDS
  slang_slang

  LINK_LIBS PUBLIC
  CIRCTComb
  CIRCTDebug
  CIRCTHW
  CIRCTHWTransforms
  CIRCTLLHD
  CIRCTLLHDTransforms
  CIRCTLTL
  CIRCTMoore
  CIRCTMooreToCore
  CIRCTMooreTransforms
  CIRCTSV
  CIRCTSeq
  CIRCTSeqTransforms
  CIRCTSupport
  CIRCTTransforms
  CIRCTVerif
  MLIRFuncDialect
  MLIRSCFDialect
  MLIRTranslateLib
  PRIVATE
  slang_slang
)
