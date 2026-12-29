// Interface of `occt_fixshape`: OCCT's `FixShape` operator with one opening in it.
//
// Part of that library, and like it NOT covered by the MIT licence of the rest of
// hc-cadconv: GNU LGPL 2.1 with the Open CASCADE exception, see occt_fixshape.cpp.
#pragma once

#include <Standard_Handle.hxx>
#include <Standard_TypeDef.hxx>

class ShapeFix_Face;
class ShapeFix_Wire;
class TopoDS_Shape;

// Called once per repaired shape: the tools carry their settings, nothing is
// repaired yet.
typedef void (*FixShapePrepare)(const TopoDS_Shape&          shape,
                                const Handle(ShapeFix_Face)& sff,
                                const Handle(ShapeFix_Wire)& sfw);

// Puts this `FixShape` in OCCT's operator table. Call BEFORE the first STEP reader
// is made: the table keeps the first registration of a name.
void register_fixshape(FixShapePrepare prepare);

// The precision the repair works at on one face (small edges lower it).
Standard_Real fixshape_precision(const Handle(ShapeFix_Face)& sff, TopoDS_Shape& S);
