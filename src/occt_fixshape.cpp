// Copyright (c) 2000-2014 OPEN CASCADE SAS
// Modified by the hc-cadconv project, 2026-12-28; the changes are listed below.
//
// This file is NOT covered by the MIT licence of the rest of hc-cadconv.
// It holds code of the Open CASCADE Technology software library, version 7.9.3:
//
//   fix_shape          `fixshape`, src/ShapeProcess/ShapeProcess_OperLibrary.cxx
//                      (created on 2000-08-31 by Andrey BETENEV)
//   fixshape_precision the precision step of `ShapeFix_Face::Perform`,
//                      src/ShapeFix/ShapeFix_Face.cxx
//
// This library is free software; you can redistribute it and/or modify it under
// the terms of the GNU Lesser General Public License version 2.1 as published
// by the Free Software Foundation, with special exception defined in the file
// OCCT_LGPL_EXCEPTION.txt. Consult the file LICENSE_LGPL_21.txt included in OCCT
// distribution for complete text of the license and disclaimer of any warranty.
//
// Changes against OCCT 7.9.3:
//   - `fixshape` is renamed `fix_shape`; one block, marked CHANGED, calls the
//     program's `prepare` once the tools are set up and before the repair runs;
//   - the precision step is taken out of its class into a function of its own;
//   - `register_fixshape` is added.
//
// It is built as a library of its own (CMakeLists.txt, target `occt_fixshape`).
#include "occt_fixshape.h"

#include <Message_ProgressScope.hxx>
#include <Precision.hxx>
#include <ShapeExtend_MsgRegistrator.hxx>
#include <ShapeFix.hxx>
#include <ShapeFix_Face.hxx>
#include <ShapeFix_Shape.hxx>
#include <ShapeFix_Shell.hxx>
#include <ShapeFix_Solid.hxx>
#include <ShapeFix_Wire.hxx>
#include <ShapeProcess.hxx>
#include <ShapeProcess_ShapeContext.hxx>
#include <ShapeProcess_UOperator.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopoDS_Shape.hxx>

static FixShapePrepare thePrepare = nullptr;

Standard_Real fixshape_precision(const Handle(ShapeFix_Face)& sff, TopoDS_Shape& S)
{
  const Standard_Real aSavPreci = sff->Precision();
  if (sff->AutoCorrectPrecisionMode())
  {
    Standard_Real size     = ShapeFix::LeastEdgeSize(S);
    Standard_Real newpreci = Min(aSavPreci, size / 2.);
    newpreci               = newpreci * 1.00001;
    if (aSavPreci > newpreci && newpreci > Precision::Confusion())
      return newpreci;
  }
  return aSavPreci;
}

static Standard_Boolean fix_shape(const Handle(ShapeProcess_Context)& context,
                                  const Message_ProgressRange&        theProgress)
{
  Handle(ShapeProcess_ShapeContext) ctx = Handle(ShapeProcess_ShapeContext)::DownCast(context);
  if (ctx.IsNull())
    return Standard_False;

  // activate message mechanism if it is supported by context
  Handle(ShapeExtend_MsgRegistrator) msg;
  if (!ctx->Messages().IsNull())
    msg = new ShapeExtend_MsgRegistrator;

  Handle(ShapeFix_Shape) sfs = new ShapeFix_Shape;
  Handle(ShapeFix_Face)  sff = sfs->FixFaceTool();
  Handle(ShapeFix_Wire)  sfw = sfs->FixWireTool();
  sfs->SetMsgRegistrator(msg);

  sfs->SetPrecision(ctx->RealVal("Tolerance3d", Precision::Confusion()));
  sfs->SetMinTolerance(ctx->RealVal("MinTolerance3d", Precision::Confusion()));
  sfs->SetMaxTolerance(ctx->RealVal("MaxTolerance3d", Precision::Confusion()));

  sfs->FixFreeShellMode()      = ctx->IntegerVal("FixFreeShellMode", -1);
  sfs->FixFreeFaceMode()       = ctx->IntegerVal("FixFreeFaceMode", -1);
  sfs->FixFreeWireMode()       = ctx->IntegerVal("FixFreeWireMode", -1);
  sfs->FixSameParameterMode()  = ctx->IntegerVal("FixSameParameterMode", -1);
  sfs->FixSolidMode()          = ctx->IntegerVal("FixSolidMode", -1);
  sfs->FixVertexPositionMode() = ctx->IntegerVal("FixVertexPositionMode", 0);
  sfs->FixVertexTolMode()      = ctx->IntegerVal("FixVertexToleranceMode", -1);

  sfs->FixSolidTool()->FixShellMode()            = ctx->IntegerVal("FixShellMode", -1);
  sfs->FixSolidTool()->FixShellOrientationMode() = ctx->IntegerVal("FixShellOrientationMode", -1);
  sfs->FixSolidTool()->CreateOpenSolidMode() =
    ctx->BooleanVal("CreateOpenSolidMode", Standard_True);

  sfs->FixShellTool()->FixFaceMode() = ctx->IntegerVal("FixFaceMode", -1);
  sfs->FixShellTool()->SetNonManifoldFlag(ctx->IsNonManifold());
  sfs->FixShellTool()->FixOrientationMode() = ctx->IntegerVal("FixFaceOrientationMode", -1);

  // parameters for ShapeFix_Face
  sff->FixWireMode()              = ctx->IntegerVal("FixWireMode", -1);
  sff->FixOrientationMode()       = ctx->IntegerVal("FixOrientationMode", -1);
  sff->FixAddNaturalBoundMode()   = ctx->IntegerVal("FixAddNaturalBoundMode", -1);
  sff->FixMissingSeamMode()       = ctx->IntegerVal("FixMissingSeamMode", -1);
  sff->FixSmallAreaWireMode()     = ctx->IntegerVal("FixSmallAreaWireMode", -1);
  sff->RemoveSmallAreaFaceMode()  = ctx->IntegerVal("RemoveSmallAreaFaceMode", -1);
  sff->FixIntersectingWiresMode() = ctx->IntegerVal("FixIntersectingWiresMode", -1);
  sff->FixLoopWiresMode()         = ctx->IntegerVal("FixLoopWiresMode", -1);
  sff->FixSplitFaceMode()         = ctx->IntegerVal("FixSplitFaceMode", -1);

  // parameters for ShapeFix_Wire
  sfw->ModifyTopologyMode()      = ctx->BooleanVal("ModifyTopologyMode", Standard_False);
  sfw->ModifyGeometryMode()      = ctx->BooleanVal("ModifyGeometryMode", Standard_True);
  sfw->ClosedWireMode()          = ctx->BooleanVal("ClosedWireMode", Standard_True);
  sfw->PreferencePCurveMode()    = ctx->BooleanVal("PreferencePCurveMode", Standard_True);
  sfw->FixReorderMode()          = ctx->IntegerVal("FixReorderMode", -1);
  sfw->FixSmallMode()            = ctx->IntegerVal("FixSmallMode", -1);
  sfw->FixConnectedMode()        = ctx->IntegerVal("FixConnectedMode", -1);
  sfw->FixEdgeCurvesMode()       = ctx->IntegerVal("FixEdgeCurvesMode", -1);
  sfw->FixDegeneratedMode()      = ctx->IntegerVal("FixDegeneratedMode", -1);
  sfw->FixLackingMode()          = ctx->IntegerVal("FixLackingMode", -1);
  sfw->FixSelfIntersectionMode() = ctx->IntegerVal("FixSelfIntersectionMode", -1);
  sfw->ModifyRemoveLoopMode()    = ctx->IntegerVal("RemoveLoopMode", -1);
  sfw->FixReversed2dMode()       = ctx->IntegerVal("FixReversed2dMode", -1);
  sfw->FixRemovePCurveMode()     = ctx->IntegerVal("FixRemovePCurveMode", -1);
  sfw->FixRemoveCurve3dMode()    = ctx->IntegerVal("FixRemoveCurve3dMode", -1);
  sfw->FixAddPCurveMode()        = ctx->IntegerVal("FixAddPCurveMode", -1);
  sfw->FixAddCurve3dMode()       = ctx->IntegerVal("FixAddCurve3dMode", -1);
  sfw->FixShiftedMode()          = ctx->IntegerVal("FixShiftedMode", -1);
  sfw->FixSeamMode()             = ctx->IntegerVal("FixSeamMode", -1);
  sfw->FixSameParameterMode()    = ctx->IntegerVal("FixEdgeSameParameterMode", -1);
  sfw->FixNotchedEdgesMode()     = ctx->IntegerVal("FixNotchedEdgesMode", -1);
  sfw->FixTailMode()             = ctx->IntegerVal("FixTailMode", 0);
  sfw->SetMaxTailAngle(ctx->RealVal("MaxTailAngle", 0) * (M_PI / 180));
  sfw->SetMaxTailWidth(ctx->RealVal("MaxTailWidth", -1));
  sfw->FixSelfIntersectingEdgeMode() = ctx->IntegerVal("FixSelfIntersectingEdgeMode", -1);
  sfw->FixIntersectingEdgesMode()    = ctx->IntegerVal("FixIntersectingEdgesMode", -1);
  sfw->FixNonAdjacentIntersectingEdgesMode() =
    ctx->IntegerVal("FixNonAdjacentIntersectingEdgesMode", -1);
  // CHANGED: the program looks at the shape and the tools before the repair runs
  if (thePrepare)
    thePrepare(ctx->Result(), sff, sfw);

  Message_ProgressScope aPS(theProgress, NULL, 2);
  if (sfw->FixTailMode() == 1)
  {
    sfw->FixTailMode() = 0;
    sfs->Init(ctx->Result());
    sfs->Perform(aPS.Next());
    sfw->FixTailMode() = 1;
    if (aPS.UserBreak())
    {
      return Standard_False;
    }

    TopoDS_Shape result = sfs->Shape();
    if (result != ctx->Result() || (!msg.IsNull() && !msg->MapShape().IsEmpty()))
    {
      ctx->RecordModification(sfs->Context(), msg);
      ctx->SetResult(result);
    }
  }

  sfs->Init(ctx->Result());
  sfs->Perform(aPS.Next());
  if (aPS.UserBreak())
  {
    return Standard_False;
  }

  TopoDS_Shape result = sfs->Shape();
  if ((result != ctx->Result()) || (!msg.IsNull() && !msg->MapShape().IsEmpty()))
  {
    ctx->RecordModification(sfs->Context(), msg);
    ctx->SetResult(result);
  }
  return Standard_True;
}

void register_fixshape(FixShapePrepare prepare)
{
  thePrepare = prepare;
  ShapeProcess::RegisterOperator("FixShape", new ShapeProcess_UOperator(fix_shape));
}
