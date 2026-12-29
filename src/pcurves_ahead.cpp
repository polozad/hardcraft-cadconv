// The 2D curves the shape repair needs, computed ahead on all cores.
//
// A STEP file may carry no 2D trim curves (Plasticity's writer sends none), so the
// repair that follows the transfer projects every edge onto every face it bounds:
// a third of a big file's conversion, one face after another. The repair itself
// cannot run in parallel (a face reads the vertices and edges its neighbour has
// already changed), the projections can: each reads one curve and one surface.
//
//   1. every face gets a private copy of its topology (the geometry is shared,
//      read only) and the repair's own first pass runs on it, all faces at once;
//      a recording projector keeps each result under EVERYTHING it was computed
//      from;
//   2. the repair then runs as always, one face after another. Its projector asks
//      the record first. Equal inputs = the stored result, anything else (a vertex
//      tolerance the neighbour has moved) = computed on the spot, as before.
//
// So the repair decides exactly what it decided before; only the waiting is gone.
// The repair itself is OCCT's, in `occt_fixshape` (a library under its own licence).
#include "pcurves_ahead.h"
#include "occt_fixshape.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Geom2d_Curve.hxx>
#include <Geom_Curve.hxx>
#include <Geom_Surface.hxx>
#include <OSD_Parallel.hxx>
#include <Precision.hxx>
#include <ShapeAnalysis_Surface.hxx>
#include <ShapeBuild_ReShape.hxx>
#include <ShapeConstruct_ProjectCurveOnSurface.hxx>
#include <ShapeFix_Edge.hxx>
#include <ShapeFix_Face.hxx>
#include <ShapeFix_Wire.hxx>
#include <Standard_Failure.hxx>
#include <Standard_ErrorHandler.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Wire.hxx>

namespace
{
// The projector is a protected member; a derived class may name it.
struct Peek : ShapeFix_Edge
{
  static Handle(ShapeConstruct_ProjectCurveOnSurface) ShapeFix_Edge::*projector()
  {
    return &Peek::myProjector;
  }
};

// Everything `Perform` reads besides the surface's own lazy caches.
struct Inputs
{
  const Geom_Curve *c3d;
  const Geom_Surface *surf;
  double first, last, tol_first, tol_last, preci;
  double p3[6], p2[4];              // the ends of the previous edge's projection
  int adjust, n;

  // The end tolerances are compared only where they are read: at a surface's
  // singular points (a cone's tip). The neighbours' repair moves them all the time.
  bool same(const Inputs &o, bool tolerances) const
  {
    if (c3d != o.c3d || surf != o.surf || first != o.first || last != o.last
        || (tolerances && (tol_first != o.tol_first || tol_last != o.tol_last))
        || preci != o.preci || adjust != o.adjust || n != o.n)
      return false;
    return std::memcmp(p3, o.p3, sizeof(double) * 3 * n) == 0
           && std::memcmp(p2, o.p2, sizeof(double) * 2 * n) == 0;
  }
};

struct Result
{
  Inputs in;
  Handle(Geom2d_Curve) c2d;
  gp_Pnt p3[2];
  gp_Pnt2d p2[2];
  int status, n;
  bool ok, singular;
};

class Projector : public ShapeConstruct_ProjectCurveOnSurface
{
protected:
  Inputs inputs(const Handle(Geom_Curve) & c, double f, double l, double tf, double tl) const
  {
    Inputs k;
    k.c3d = c.get();
    k.surf = mySurf.IsNull() ? nullptr : mySurf->Surface().get();
    k.first = f; k.last = l; k.tol_first = tf; k.tol_last = tl; k.preci = myPreci;
    k.adjust = myAdjustOverDegen; k.n = myNbCashe;
    for (int i = 0; i < k.n; ++i)
    {
      k.p3[3 * i] = myCashe3d[i].X(); k.p3[3 * i + 1] = myCashe3d[i].Y();
      k.p3[3 * i + 2] = myCashe3d[i].Z();
      k.p2[2 * i] = myCashe2d[i].X(); k.p2[2 * i + 1] = myCashe2d[i].Y();
    }
    return k;
  }

  bool singular() const
  {
    double preci, from, to;
    gp_Pnt p;
    gp_Pnt2d a, b;
    Standard_Boolean u_iso;
    for (int i = 1; mySurf->Singularity(i, preci, p, a, b, from, to, u_iso); ++i)
      if (preci <= Precision::Confusion())
        return true;
    return false;
  }
};

class Record : public Projector
{
public:
  std::vector<Result> *out = nullptr;

  Standard_Boolean Perform(Handle(Geom_Curve) & c3d, const Standard_Real f, const Standard_Real l,
                           Handle(Geom2d_Curve) & c2d, const Standard_Real tf,
                           const Standard_Real tl) override
  {
    Result r;
    r.in = inputs(c3d, f, l, tf, tl);
    const Handle(Geom_Curve) was = c3d;
    r.ok = ShapeConstruct_ProjectCurveOnSurface::Perform(c3d, f, l, c2d, tf, tl);
    if (r.in.surf && c3d == was && !c2d.IsNull())
    {
      r.c2d = c2d; r.status = myStatus; r.n = myNbCashe;
      r.singular = singular();
      for (int i = 0; i < 2; ++i) { r.p3[i] = myCashe3d[i]; r.p2[i] = myCashe2d[i]; }
      out->push_back(r);
    }
    return r.ok;
  }
};

class Replay : public Projector
{
public:
  std::unordered_map<const Geom_Curve *, std::vector<Result>> table;
  int hits = 0, misses = 0;

  ~Replay() override
  {
    if (std::getenv("HC_CADCONV_DEBUG"))
      std::printf("T repair: %d projection(s) taken from the record, %d computed\n", hits, misses);
  }

  Standard_Boolean Perform(Handle(Geom_Curve) & c3d, const Standard_Real f, const Standard_Real l,
                           Handle(Geom2d_Curve) & c2d, const Standard_Real tf,
                           const Standard_Real tl) override
  {
    const auto it = table.find(c3d.get());
    if (it != table.end())
    {
      const Inputs k = inputs(c3d, f, l, tf, tl);
      for (size_t i = 0; i < it->second.size(); ++i)
      {
        if (!it->second[i].in.same(k, it->second[i].singular))
          continue;
        const Result r = it->second[i];
        it->second.erase(it->second.begin() + i);       // one curve, one edge
        c2d = r.c2d; myStatus = r.status; myNbCashe = r.n;
        for (int j = 0; j < 2; ++j) { myCashe3d[j] = r.p3[j]; myCashe2d[j] = r.p2[j]; }
        ++hits;
        return r.ok;
      }
    }
    ++misses;
    return ShapeConstruct_ProjectCurveOnSurface::Perform(c3d, f, l, c2d, tf, tl);
  }
};

// The face on edges and vertices of its own; curves and surface stay shared.
TopoDS_Face private_face(const TopoDS_Face &face)
{
  BRep_Builder B;
  TopTools_DataMapOfShapeShape own;
  const auto vertex = [&](const TopoDS_Shape &v) {
    const TopoDS_Shape key = v.Oriented(TopAbs_FORWARD);
    if (!own.IsBound(key))
      own.Bind(key, key.EmptyCopied());
    return own.Find(key).Oriented(v.Orientation());
  };
  const auto edge = [&](const TopoDS_Shape &e) {
    const TopoDS_Shape key = e.Oriented(TopAbs_FORWARD);
    if (!own.IsBound(key))
    {
      TopoDS_Shape c = key.EmptyCopied();
      for (TopoDS_Iterator v(key, Standard_False); v.More(); v.Next())
        B.Add(c, vertex(v.Value()));
      c.Closed(key.Closed());
      own.Bind(key, c);
    }
    return own.Find(key).Oriented(e.Orientation());
  };
  TopoDS_Shape out = face.EmptyCopied();
  const TopAbs_Orientation o = out.Orientation();
  out.Orientation(TopAbs_FORWARD);
  for (TopoDS_Iterator w(face, Standard_False); w.More(); w.Next())
  {
    if (w.Value().ShapeType() != TopAbs_WIRE)
      continue;
    TopoDS_Shape c = w.Value().EmptyCopied();
    const TopAbs_Orientation wo = c.Orientation();
    c.Orientation(TopAbs_FORWARD);
    for (TopoDS_Iterator e(w.Value(), Standard_False); e.More(); e.Next())
      B.Add(c, e.Value().ShapeType() == TopAbs_EDGE ? edge(e.Value()) : e.Value());
    c.Orientation(wo);
    c.Closed(w.Value().Closed());
    B.Add(out, c);
  }
  out.Orientation(o);
  return TopoDS::Face(out);
}

// The first pass of ShapeFix_Face::Perform over the wires of one private face,
// up to and with the 2D curves.
void record_face(const TopoDS_Face &face, const Handle(ShapeFix_Face) & sff,
                 const Handle(ShapeFix_Wire) & sfw, std::vector<Result> &out)
{
  TopoDS_Shape S = private_face(face);
  Handle(ShapeFix_Wire) fw = new ShapeFix_Wire;
  Handle(Record) rec = new Record;
  rec->out = &out;
  (*fw->FixEdgeTool()).*Peek::projector() = rec;
  fw->SetContext(new ShapeBuild_ReShape);
  fw->SetPrecision(fixshape_precision(sff, S));
  fw->SetMinTolerance(sfw->MinTolerance());
  fw->SetMaxTolerance(sfw->MaxTolerance());
  fw->ModifyTopologyMode() = sfw->ModifyTopologyMode();
  fw->ModifyGeometryMode() = sfw->ModifyGeometryMode();
  fw->ClosedWireMode() = sfw->ClosedWireMode();
  fw->PreferencePCurveMode() = sfw->PreferencePCurveMode();
  fw->FixReorderMode() = sfw->FixReorderMode();
  fw->FixSmallMode() = sfw->FixSmallMode();
  fw->FixConnectedMode() = sfw->FixConnectedMode();
  fw->FixEdgeCurvesMode() = sfw->FixEdgeCurvesMode();
  fw->FixReversed2dMode() = sfw->FixReversed2dMode();
  fw->FixRemovePCurveMode() = sfw->FixRemovePCurveMode();
  fw->FixAddPCurveMode() = sfw->FixAddPCurveMode();
  // what follows the 2D curves is the repair's own business
  fw->FixRemoveCurve3dMode() = 0;
  fw->FixAddCurve3dMode() = 0;
  fw->FixSeamMode() = 0;
  fw->FixShiftedMode() = 0;
  fw->FixSameParameterMode() = 0;
  fw->FixVertexToleranceMode() = 0;
  fw->FixDegeneratedMode() = 0;
  fw->FixNotchedEdgesMode() = 0;
  fw->FixTailMode() = 0;
  fw->FixSelfIntersectionMode() = 0;
  fw->FixLackingMode() = 0;
  fw->SetFace(TopoDS::Face(S));
  for (TopoDS_Iterator w(S, Standard_False); w.More(); w.Next())
  {
    fw->Load(TopoDS::Wire(w.Value()));
    if (fw->NbEdges())
      fw->Perform();
  }
}

void project_ahead(const TopoDS_Shape &shape, const Handle(ShapeFix_Face) & sff,
                   const Handle(ShapeFix_Wire) & sfw, Replay &replay)
{
  TopTools_IndexedMapOfShape faces;
  TopExp::MapShapes(shape, TopAbs_FACE, faces);
  std::vector<std::vector<Result>> out(faces.Extent());
  OSD_Parallel::For(0, faces.Extent(), [&](const Standard_Integer i) {
    try
    {
      OCC_CATCH_SIGNALS
      if (!BRep_Tool::Surface(TopoDS::Face(faces(i + 1))).IsNull())
        record_face(TopoDS::Face(faces(i + 1)), sff, sfw, out[i]);
    }
    catch (...)
    {                               // the repair meets the face itself
    }
  });
  for (std::vector<Result> &face : out)
    for (Result &r : face)
      replay.table[r.in.c3d].push_back(r);
}

void prepare(const TopoDS_Shape &shape, const Handle(ShapeFix_Face) & sff,
             const Handle(ShapeFix_Wire) & sfw)
{
  Handle(Replay) replay = new Replay;
  project_ahead(shape, sff, sfw, *replay);
  (*sfw->FixEdgeTool()).*Peek::projector() = replay;
}
}  // namespace

void compute_pcurves_ahead()
{
  register_fixshape(prepare);
}
