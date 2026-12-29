// The conversion: read STEP, tessellate, emit the sidecars off the SAME face
// traversal that orders the glb primitives, write the glb.
//
// A port of the python reference implementation, in four stages: the skeleton
// plus the three importer pins, the uv/oracle sidecars, the per-body split
// (parts.json), and the torn re-mesh.
#include "convert.h"
#include "heal.h"
#include "json.h"
#include "oracle.h"
#include "outputs.h"
#include "parts.h"
#include "pcurves_ahead.h"
#include "refine.h"
#include "repair.h"

#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <Bnd_Box.hxx>
#include <BRepBndLib.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Tool.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <Message_ProgressRange.hxx>
#include <OSD_Parallel.hxx>
#include <RWGltf_CafWriter.hxx>
#include <STEPCAFControl_Reader.hxx>
#include <TColStd_IndexedDataMapOfStringString.hxx>
#include <TCollection_AsciiString.hxx>
#include <TCollection_ExtendedString.hxx>
#include <TDF_LabelSequence.hxx>
#include <TDocStd_Document.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_TShape.hxx>
#include <TopoDS_Vertex.hxx>
#include <TransferBRep.hxx>
#include <Transfer_TransientProcess.hxx>
#include <TopLoc_Location.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFDoc_ShapeTool.hxx>
#include <XSControl_TransferReader.hxx>
#include <XSControl_WorkSession.hxx>
#include <Interface_InterfaceModel.hxx>
#include <StepData_StepModel.hxx>
#include <StepGeom_Surface.hxx>
#include <StepShape_FaceSurface.hxx>

// math.radians without <cmath>'s M_PI (not standard on MSVC without a define)
static const double DEG2RAD = 0.017453292519943295;

// ── AUTHOR-UNIT PARSER (unit-abstract, PROTOCOL 2) ───────────────────────────
// mm per author length unit, parsed from the SAME DATA-section unit entities
// OCC reads to normalise (SI_UNIT / CONVERSION_BASED_UNIT in the length
// contexts) — dividing OCC's mm by this recovers the numbers the author typed.
// StepData_StepModel::LocalLengthUnit() is NOT populated by the reader (probed
// 2026-08-20 via OCP: 1.0 on both a mm and a metre file), hence text.

// mm-per-unit of an SI length unit inside a record body, or -1.
static double si_length_mm(const std::string &s)
{
  size_t p = s.find("SI_UNIT");
  while (p != std::string::npos)
  {
    const size_t q = s.find('(', p);
    const size_t r = q == std::string::npos ? q : s.find(')', q);
    if (r == std::string::npos)
      return -1.0;
    const std::string args = s.substr(q + 1, r - q - 1);
    if (args.find(".METRE.") != std::string::npos)
    {
      if (args.find(".MILLI.") != std::string::npos) return 1.0;
      if (args.find(".CENTI.") != std::string::npos) return 10.0;
      if (args.find(".DECI.") != std::string::npos) return 100.0;
      if (args.find(".MICRO.") != std::string::npos) return 1e-3;
      if (args.find(".NANO.") != std::string::npos) return 1e-6;
      if (args.find(".KILO.") != std::string::npos) return 1e6;
      return 1000.0;                       // plain METRE
    }
    p = s.find("SI_UNIT", r);
  }
  return -1.0;
}

// Every "#N" reference inside a record body.
static std::vector<int> step_refs(const std::string &s)
{
  std::vector<int> out;
  for (size_t i = 0; i + 1 < s.size(); ++i)
    if (s[i] == '#' && std::isdigit(static_cast<unsigned char>(s[i + 1])))
    {
      int v = 0;
      size_t j = i + 1;
      while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j])))
        v = v * 10 + (s[j++] - '0');
      out.push_back(v);
      i = j - 1;
    }
  return out;
}

// mm per AUTHOR length unit of the file. SI lengths (MILLI/CENTI/…/METRE) and
// CONVERSION_BASED_UNIT (inch = LENGTH_MEASURE(25.4) x an SI base). Multiple
// contexts: most common factor wins. Unparseable -> 1.0 (treat OCC mm as the
// author unit — correct for the mm-authored norm) with a printed note.
static double step_unit_mm(const std::string &step_path)
{
  std::ifstream fh(step_path, std::ios::binary);
  if (!fh)
    return 1.0;
  std::stringstream buf;
  buf << fh.rdbuf();
  const std::string text = buf.str();
  size_t ds = text.find("DATA;");
  if (ds == std::string::npos)
    ds = 0;
  size_t de = text.find("ENDSEC;", ds);
  if (de == std::string::npos)
    de = text.size();

  std::unordered_map<int, std::string> ents;
  size_t pos = ds;
  while (pos < de)
  {
    size_t end = text.find(';', pos);
    if (end == std::string::npos || end > de)
      end = de;
    std::string rec = text.substr(pos, end - pos);
    pos = end + 1;
    const size_t h = rec.find('#');
    if (h == std::string::npos)
      continue;
    size_t j = h + 1;
    int id = 0;
    while (j < rec.size() && std::isdigit(static_cast<unsigned char>(rec[j])))
      id = id * 10 + (rec[j++] - '0');
    const size_t eq = rec.find('=', j);
    if (id > 0 && eq != std::string::npos)
      ents[id] = rec.substr(eq + 1);
  }

  std::map<double, int> factors;
  for (const auto &kv : ents)
  {
    const std::string &body = kv.second;
    if (body.find("LENGTH_UNIT") == std::string::npos)
      continue;
    if (body.find("CONVERSION_BASED_UNIT") != std::string::npos)
    {
      for (const int ref : step_refs(body))
      {
        const auto it = ents.find(ref);
        if (it == ents.end())
          continue;
        const size_t m = it->second.find("LENGTH_MEASURE");
        if (m == std::string::npos)
          continue;
        const size_t q = it->second.find('(', m);
        if (q == std::string::npos)
          continue;
        const double val = std::atof(it->second.c_str() + q + 1);
        double base = -1.0;
        for (const int r2 : step_refs(it->second))
        {
          const auto it2 = ents.find(r2);
          if (it2 != ents.end())
          {
            const double b = si_length_mm(it2->second);
            if (b > 0.0)
              base = b;
          }
        }
        if (val > 0.0)
          ++factors[val * (base > 0.0 ? base : 1.0)];
        break;
      }
    }
    else
    {
      const double f = si_length_mm(body);
      if (f > 0.0)
        ++factors[f];
    }
  }
  if (factors.empty())
  {
    std::printf("hc-cadconv: no length unit parsed from the header — "
                "treating OCC mm as author units\n");
    return 1.0;
  }
  double best = 1.0;
  int n = -1;
  for (const auto &kv : factors)
    if (kv.second > n)
    {
      best = kv.first;
      n = kv.second;
    }
  if (factors.size() > 1)
    std::printf("hc-cadconv: mixed length units in header — using %g mm/unit\n",
                best);
  return best;
}

// Explosion guard (unit-abstract, layer 0): the effective chordal deflection is
// floored at this fraction of the BODY's own bbox extent, so a huge or
// out-of-scale model can never tessellate into tens of millions of triangles
// (measured: 0.05 mm on a 45-m-normalised model = 47+ min / 42 GB; floored =
// seconds). Per-body — a small part in a large assembly meshes by its own size.
static const double DEFL_FLOOR_FRAC = 2e-4;

static double defl_floor_mm(const TopoDS_Shape &shape)
{
  try
  {
    Bnd_Box box;
    BRepBndLib::Add(shape, box, Standard_False);
    if (box.IsVoid())
      return 0.0;
    Standard_Real xmin, ymin, zmin, xmax, ymax, zmax;
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
    double ext = xmax - xmin;
    if (ymax - ymin > ext) ext = ymax - ymin;
    if (zmax - zmin > ext) ext = zmax - zmin;
    return ext * DEFL_FLOOR_FRAC;
  }
  catch (const Standard_Failure &)
  {
    return 0.0;
  }
}

// The STEP #ident of the ADVANCED_FACE a shape face came from, or 0. THE exact
// face<->primitive correlation: the identity
// hashes are computed off the .stp TEXT per entity — correlating them by shell
// ORDER broke on re-exports (Plasticity renumbers entities, the sort-by-id
// order permutes, every identity lands on the wrong face — live round 9).
// A located copy (assembly placement) may miss the map — retried unlocated.
//
// The lookup goes through `EidIndex`, built ONCE per conversion:
// `EntityFromShapeResult(shape, -1)` scans every mapped entity of the transfer
// per call, so one call per face was O(faces x entities) — 33.5 s of axg.stp's
// 45 s import (2026-10-11). The index buckets the mapped FACE results by TShape
// (OCC's three matches — equal, same, partner — all share it) in mapping order,
// and `find` keeps OCC's priorities: the first EQUAL shape, else the last SAME
// one, else the last PARTNER. Same entity, same #ident, as the scan.
class EidIndex
{
public:
  explicit EidIndex(const Handle(XSControl_TransferReader) & tr)
  {
    if (tr.IsNull())
      return;
    const Handle(Transfer_TransientProcess) tp = tr->TransientProcess();
    if (tp.IsNull())
      return;
    for (int i = 1; i <= tp->NbMapped(); ++i)
    {
      try
      {
        const Handle(Standard_Transient) ent = tp->Mapped(i);
        const TopoDS_Shape sh = TransferBRep::ShapeResult(tp, ent);
        if (sh.IsNull())
          continue;
        if (sh.ShapeType() == TopAbs_FACE)
        {
          by_tshape_[sh.TShape().get()].push_back(Entry{sh, ent});
          continue;
        }
        // A FACE entity whose result is not one face: the transfer's shape
        // fixing split it in two, and neither piece had an identity (eid 0).
        // Index each piece under the face's entity, so the pieces keep its
        // #ident. Face entities only: a shell or a solid would claim every
        // face it holds.
        if (Handle(StepShape_FaceSurface)::DownCast(ent).IsNull())
          continue;
        for (TopExp_Explorer ex(sh, TopAbs_FACE); ex.More(); ex.Next())
          by_tshape_[ex.Current().TShape().get()].push_back(
              Entry{ex.Current(), ent});
      }
      catch (const Standard_Failure &)
      {
        continue;
      }
    }
  }

  Handle(Standard_Transient) find(const TopoDS_Shape &res) const
  {
    Handle(Standard_Transient) same, partner;
    const auto it = by_tshape_.find(res.TShape().get());
    if (it == by_tshape_.end())
      return partner;
    for (const Entry &c : it->second)
    {
      if (c.shape == res)
        return c.ent;
      if (c.shape.IsSame(res))
        same = c.ent;
      partner = c.ent;              // one TShape: every candidate is a partner
    }
    return !same.IsNull() ? same : partner;
  }

private:
  struct Entry
  {
    TopoDS_Shape shape;
    Handle(Standard_Transient) ent;
  };
  std::unordered_map<const TopoDS_TShape *, std::vector<Entry>> by_tshape_;
};

static int face_eid(const EidIndex &eids,
                    const Handle(StepData_StepModel) & model,
                    const TopoDS_Face &face)
{
  // A face the writer-split heal rebuilt is a NEW shape the transfer map has
  // never seen — HEAL_ALIAS carries its eid (the earlier piece's).
  const TopoDS_Shape variants[2] = {face, face.Located(TopLoc_Location())};
  for (const TopoDS_Shape &shp : variants)
  {
    const int i = HEAL_ALIAS.faces.FindIndex(shp);
    if (i)
      return HEAL_ALIAS.face_eids[i - 1];
  }
  if (model.IsNull())
    return 0;
  for (const TopoDS_Shape &shp : variants)
  {
    try
    {
      const Handle(Standard_Transient) ent = eids.find(shp);
      if (ent.IsNull())
        continue;
      const int num = model->Number(ent);
      if (num <= 0)
        continue;
      const int ident = model->IdentLabel(ent);
      return ident > 0 ? ident : num;
    }
    catch (const Standard_Failure &)
    {
      continue;
    }
  }
  return 0;
}

// Wall-clock seconds since `t0` — the stage timings the import log prints
// (axg.stp 2026-10-11: 80 s, and nothing said where).
using Clock = std::chrono::steady_clock;
static double secs_since(Clock::time_point t0)
{
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

// LOST FACES BY NAME (2026-10-11, axg.stp: faces went missing). The import
// note only COUNTED them, so a missing side plate surfaced as a cover refusing
// an «open edge» two steps later. One line per face that will not reach the
// mesh: its STEP #ident (findable in the file), its surface kind, its size and
// centre in AUTHOR units, CAD frame. Text for the import log — not a sidecar
// channel, so the python reference and the parity gate are untouched.
static void report_lost_face(const TopoDS_Face &face, const char *why,
                             const EidIndex &eids,
                             const Handle(StepData_StepModel) & model)
{
  Bnd_Box box;
  try
  {
    BRepBndLib::Add(face, box, Standard_False);   // geometry: no triangles here
  }
  catch (const Standard_Failure &)
  {
  }
  if (box.IsVoid())
  {
    // the surface would not bound (axg #149897, a 4 µm sliver) — its corners do
    for (TopExp_Explorer ev(face, TopAbs_VERTEX); ev.More(); ev.Next())
      box.Add(BRep_Tool::Pnt(TopoDS::Vertex(ev.Current())));
  }
  char where[192] = "no extent";
  if (!box.IsVoid())
  {
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    const double s = ORACLE_SCALE;
    const double d = std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0)
                               + (z1 - z0) * (z1 - z0));
    std::snprintf(where, sizeof(where),
                  "%.3g across, centre (%.4g, %.4g, %.4g)", d * s,
                  0.5 * (x0 + x1) * s, 0.5 * (y0 + y1) * s, 0.5 * (z0 + z1) * s);
  }
  std::printf("hc-cadconv: LOST face #%d (%s, %s): %s\n",
              face_eid(eids, model, face), face_kind(face), where, why);
}

// The faces the READER dropped have no shape to measure — named by their STEP
// entity: the #ident and the surface entity OCC could not build. Walked only
// when the count says some are missing.
static void report_dropped_faces(const Handle(XSControl_TransferReader) & tr,
                                 const Handle(StepData_StepModel) & model,
                                 int expected)
{
  if (tr.IsNull() || model.IsNull())
    return;
  int found = 0;
  for (int i = 1; i <= model->NbEntities(); ++i)
  {
    const Handle(Standard_Transient) ent = model->Value(i);
    const Handle(StepShape_FaceSurface) fs =
        Handle(StepShape_FaceSurface)::DownCast(ent);   // AdvancedFace too
    if (fs.IsNull())
      continue;
    bool built = false;
    try
    {
      built = !tr->ShapeResult(ent).IsNull();
    }
    catch (const Standard_Failure &)
    {
    }
    if (built)
      continue;
    std::string surf = "?";
    if (!fs->FaceGeometry().IsNull())
    {
      surf = fs->FaceGeometry()->DynamicType()->Name();
      if (surf.rfind("StepGeom_", 0) == 0)
        surf = surf.substr(9);
    }
    const int ident = model->IdentLabel(ent);
    if (++found <= 20)
      std::printf("hc-cadconv: LOST face #%d (%s): the reader could not build "
                  "it\n", ident > 0 ? ident : i, surf.c_str());
  }
  if (found != expected)
    std::printf("hc-cadconv: %d face entit(ies) without a shape, %d counted "
                "lost\n", found, expected);
}

// How many faces the STEP FILE declares, or 0 when the model cannot be walked.
// Compared against the faces that actually reached the shape — the difference is
// what the reader DROPPED (live striker.stp: 3 OFFSET_SURFACEs over C0 splines,
// which OCC fails to build and takes the whole face with it). Without this count
// a body goes missing silently.
static int count_step_faces(STEPCAFControl_Reader &reader)
{
  try
  {
    const Handle(Interface_InterfaceModel) model =
        reader.ChangeReader().WS()->Model();
    if (model.IsNull())
      return 0;
    int n = 0;
    for (int i = 1; i <= model->NbEntities(); ++i)
    {
      const char *nm = model->Value(i)->DynamicType()->Name();
      if (nm && (std::string(nm) == "StepShape_AdvancedFace"
                 || std::string(nm) == "StepShape_FaceSurface"))
        ++n;
    }
    return n;
  }
  catch (const Standard_Failure &)
  {
    return 0;
  }
}

static void write_sidecar(Outputs &out, const std::string &path, const Json &j)
{
  if (!j.write(out.stage(path)))
    throw std::runtime_error("cannot write " + path);
}

static void write_uv_sidecar(Outputs &out, const std::string &glb_path,
                             const std::vector<UvRecord> &uv_faces)
{
  // The glb itself carries no TEXCOORD (RWGltf writes it only for textured
  // materials), so the CAD development travels beside it. Consumed by cadio/ops.py.
  Json j;
  j.begin_obj();
  j.kv("v", 1);
  j.key("faces");
  j.begin_arr();
  for (const UvRecord &r : uv_faces)
  {
    if (!r.present)
    {
      j.null();                     // the mesher kept no UV nodes for this face
      continue;
    }
    j.begin_obj();
    j.kv("n", r.n);
    j.key("uv");
    j.begin_arr();
    for (double v : r.uv)
      j.num(v);
    j.end_arr();
    j.kv("pu", r.pu);
    j.kv("pv", r.pv);
    j.end_obj();
  }
  j.end_arr();
  j.end_obj();
  write_sidecar(out, glb_path + ".uv.json", j);
}

static void write_oracle_sidecar(Outputs &out, const std::string &glb_path,
                                 const std::vector<FaceRecord> &faces,
                                 const std::vector<EdgeRecord> &edges,
                                 const std::vector<VertRecord> &verts,
                                 const std::vector<SeamRecord> &seams,
                                 const CloneSigs &sigs,
                                 const std::vector<std::string> &sig_order,
                                 const HealResult &heal)
{
  // Emptiness rule: an exporter with no analytic
  // curve left (MOI is all-NURBS) yields NO edge oracle — those edges would only
  // widen detection scope, and `has_oracle` keys off edges. Seams ride
  // regardless: a periodic NURBS wall deserves its trace anyway.
  int n_analytic = 0;
  for (const EdgeRecord &e : edges)
    if (e.kind == "line" || e.kind == "circle")
      ++n_analytic;
  bool has_eids = false;
  for (const FaceRecord &f : faces)
    if (f.eid)
    {
      has_eids = true;
      break;
    }
  // eids alone justify the sidecar: the identity correlation must reach
  // the import even for an all-NURBS exporter with no edge oracle.
  if (faces.empty() || (n_analytic == 0 && seams.empty() && !has_eids))
    return;

  Json j;
  j.begin_obj();
  j.kv("v", 1);
  j.key("faces");
  j.begin_arr();
  for (const FaceRecord &f : faces)
  {
    j.begin_obj();
    j.kv("s", f.kind);
    if (f.has_r)
      j.kv("r", f.r);
    if (f.eid)
      j.kv("e", f.eid);
    auto put_geom = [&j](const FaceGeom &g) {
      j.key("g");
      j.begin_obj();
      if (g.has_o) { j.key("o"); j.begin_arr(); for (double q : g.o) j.num(q); j.end_arr(); }
      if (g.has_d) { j.key("d"); j.begin_arr(); for (double q : g.d) j.num(q); j.end_arr(); }
      if (g.has_x) { j.key("x"); j.begin_arr(); for (double q : g.x) j.num(q); j.end_arr(); }
      if (g.has_rmaj) j.kv("rmaj", g.rmaj);
      if (g.has_rmin) j.kv("rmin", g.rmin);
      if (g.has_semi) j.kv("semi", g.semi);
      j.end_obj();
    };
    if (f.g.any())                       // optional placement block (FaceGeom)
      put_geom(f.g);
    if (f.a.present)                     // the recognised analytic (FaceAna)
    {
      j.key("a");
      j.begin_obj();
      j.kv("s", f.a.kind);
      put_geom(f.a.g);
      j.kv("gap", f.a.gap);
      j.kv("rel", f.a.rel);
      j.end_obj();
    }
    if (f.has_orient) { j.key("o"); j.boolean(f.orient_rev); }
    if (f.has_bounds)
    {
      j.key("b"); j.begin_arr(); for (double q : f.b) j.num(q); j.end_arr();
    }
    // `w` indexes edges[], so it follows the all-NURBS emptiness rule below:
    // with the edge oracle dropped whole, a dangling index is worse than no fact
    if (f.w.present && n_analytic)
    {
      j.key("w");
      j.begin_obj();
      j.key("o");
      j.begin_arr(); for (int e : f.w.outer) j.num(e); j.end_arr();
      if (!f.w.inner.empty())
      {
        j.key("i");
        j.begin_arr();
        for (const std::vector<int> &loop : f.w.inner)
        {
          j.begin_arr(); for (int e : loop) j.num(e); j.end_arr();
        }
        j.end_arr();
      }
      j.end_obj();
    }
    j.end_obj();
  }
  j.end_arr();
  j.key("edges");
  j.begin_arr();
  if (n_analytic)
    for (const EdgeRecord &e : edges)
    {
      j.begin_obj();
      j.key("a"); j.begin_arr(); for (double v : e.a) j.num(v); j.end_arr();
      j.key("b"); j.begin_arr(); for (double v : e.b) j.num(v); j.end_arr();
      j.kv("k", e.kind);
      if (e.has_circle)
      {
        j.kv("r", e.r);
        if (e.has_ellipse)
          j.kv("r2", e.r2);
        j.key("c");  j.begin_arr(); for (double v : e.c) j.num(v); j.end_arr();
        j.key("ax"); j.begin_arr(); for (double v : e.ax) j.num(v); j.end_arr();
        if (e.has_ellipse)
        {
          j.key("xd"); j.begin_arr(); for (double v : e.xd) j.num(v); j.end_arr();
        }
      }
      if (!e.f.empty())
      {
        j.key("f"); j.begin_arr(); for (int g : e.f) j.num(g); j.end_arr();
      }
      if (!e.p.empty())
      {
        // keyed by the very faces `f` just named, as STRINGS
        j.key("p");
        j.begin_obj();
        for (const EdgePcurve &pc : e.p)
        {
          j.key(std::to_string(pc.face).c_str());
          j.begin_arr();
          for (const std::vector<double> &t : pc.traces)
          {
            j.begin_arr();
            for (size_t k = 0; k + 1 < t.size(); k += 2)
            {
              j.begin_arr(); j.num(t[k]); j.num(t[k + 1]); j.end_arr();
            }
            j.end_arr();
          }
          j.end_arr();
        }
        j.end_obj();
      }
      if (e.has_v)
      {
        j.key("v"); j.begin_arr(); j.num(e.v[0]); j.num(e.v[1]); j.end_arr();
      }
      j.end_obj();
    }
  j.end_arr();
  // the 0-cells `edges[].v` indexes — dropped with the edge oracle for the
  // same reason `faces[].w` is
  if (n_analytic && !verts.empty())
  {
    j.key("verts");
    j.begin_arr();
    for (const VertRecord &v : verts)
    {
      if (!v.ok)
      {
        j.null();                   // a mute 0-cell keeps the INDEXING honest
        continue;
      }
      j.begin_arr(); for (double q : v.p) j.num(q); j.end_arr();
    }
    j.end_arr();
  }

  std::vector<const std::vector<int> *> clones;
  for (const std::string &s : sig_order)
  {
    const std::vector<int> &g = sigs.at(s);
    if (g.size() > 1)
      clones.push_back(&g);
  }
  if (!clones.empty())
  {
    j.key("clones");
    j.begin_arr();
    for (const std::vector<int> *g : clones)
    {
      j.begin_arr();
      for (int i : *g)
        j.num(i);
      j.end_arr();
    }
    j.end_arr();
  }
  if (!heal.healed.empty())          // writer splits folded back: absent = none
  {
    j.key("healed");
    j.begin_arr();
    for (const HealRecord &r : heal.healed)
    {
      j.begin_obj();
      j.kv("e", r.kept);
      j.key("gone");
      j.begin_arr();
      for (int g : r.gone)
        j.num(g);
      j.end_arr();
      j.end_obj();
    }
    j.end_arr();
  }
  if (!heal.kept.empty())            // writer splits left as the file has them
  {
    j.key("heal_kept");
    j.begin_arr();
    for (const std::vector<int> &c : heal.kept)
    {
      j.begin_arr();
      for (int e : c)
        j.num(e);
      j.end_arr();
    }
    j.end_arr();
  }
  if (!seams.empty())                // absent key = the older behaviour
  {
    j.key("seams");
    j.begin_arr();
    for (const SeamRecord &s : seams)
    {
      j.begin_obj();
      j.kv("f", s.face);
      j.key("p");
      j.begin_arr();
      for (size_t k = 0; k + 2 < s.pts.size(); k += 3)
      {
        j.begin_arr();
        j.num(s.pts[k]); j.num(s.pts[k + 1]); j.num(s.pts[k + 2]);
        j.end_arr();
      }
      j.end_arr();
      j.end_obj();
    }
    j.end_arr();
  }
  j.end_obj();
  write_sidecar(out, glb_path + ".oracle.json", j);
}

int convert(const std::string &step_path, const std::string &glb_path,
            const ConvertOpts &opts)
{
  // unit-abstract (PROTOCOL 2): everything OCC hands us is mm-normalised by
  // the DECLARED header unit; unwind it on output so the glb + sidecars carry
  // the author's own magnitudes. `lin_defl` arrives in author units → OCC mm.
  HEAL_ALIAS.clear();                 // one conversion's aliases only
  // the two passes over the file's TEXT run beside OCCT's own read
  std::future<double> unit_job =
      std::async(std::launch::async, [&] { return step_unit_mm(step_path); });
  std::future<HealPairs> pairs_job;
  if (opts.heal_splits)
    pairs_job = std::async(std::launch::async,
                           [&] { return writer_split_pairs(step_path); });

  // The document format string is part of the recipe, not decoration: the python
  // reference transfers into a "BinXCAF" document and reader/writer are proven
  // in exactly that combination.
  Handle(TDocStd_Document) doc =
      new TDocStd_Document(TCollection_ExtendedString("BinXCAF"));

  // stage timings, printed as ONE line at the end
  const Clock::time_point t_start = Clock::now();
  Clock::time_point t_mark = t_start;
  double t_read = 0, t_transfer = 0, t_mesh = 0, t_refine = 0, t_records = 0,
         t_edges = 0, t_sidecars = 0, t_glb = 0;

  compute_pcurves_ahead();          // before the reader: the first registration stays
  STEPCAFControl_Reader reader;
  reader.SetNameMode(Standard_True);   // part names -> XCAF labels (8c uses them)
  if (reader.ReadFile(step_path.c_str()) != IFSelect_RetDone)
    throw std::runtime_error("STEP read failed: " + step_path);
  const double unit_mm = unit_job.get();
  ORACLE_SCALE = 1.0 / unit_mm;
  const double lin_mm = opts.lin_defl * unit_mm;
  std::printf("hc-cadconv: author unit = %g mm; deflection %g unit(s) = %g mm\n",
              unit_mm, opts.lin_defl, lin_mm);
  t_read = secs_since(t_mark);
  t_mark = Clock::now();
  if (!reader.Transfer(doc))
    throw std::runtime_error("STEP transfer failed: " + step_path);
  // The glb writer takes its input unit from the DOCUMENT's length unit (the
  // Perform(doc) overload overrides a manual SetInputLengthUnit — probed
  // 2026-08-20 on the python twin). Override the doc: one model unit (OCC mm)
  // worth 1/unit_mm «metres» makes the written numbers the AUTHOR magnitudes.
  XCAFDoc_DocumentTool::SetLengthUnit(doc, 1.0 / unit_mm);

  Handle(XCAFDoc_ShapeTool) shape_tool =
      XCAFDoc_DocumentTool::ShapeTool(doc->Main());
  TDF_LabelSequence labels;
  shape_tool->GetFreeShapes(labels);
  if (labels.Length() == 0)
    throw std::runtime_error("no shapes in STEP");

  Handle(XSControl_TransferReader) tr;   // shape -> STEP entity map
  Handle(StepData_StepModel) step_model; // entity -> file #ident
  try
  {
    tr = reader.ChangeReader().WS()->TransferReader();
    step_model = Handle(StepData_StepModel)::DownCast(
        reader.ChangeReader().WS()->Model());
  }
  catch (const Standard_Failure &)
  {
    tr.Nullify();                   // no map: bodies fall back to index names
    step_model.Nullify();
  }
  const EidIndex eids(tr);          // face -> STEP entity, once (not per face)

  // STEP WRITER SPLITS (see heal.h): restore the faces the
  // HOOPS writer cut on their period origin — BEFORE the parts are taken, so
  // the mesher, every sidecar and the glb writer read the healed B-rep
  HealResult heal;
  if (opts.heal_splits)
  {
    const HealPairs pairs = pairs_job.get();
    if (!pairs.empty())
    {
      heal = heal_writer_splits(
          shape_tool, pairs,
          [&](const TopoDS_Face &f) { return face_eid(eids, step_model, f); },
          [&](const TopoDS_Shape &s) { return solid_name(tr, s); });
      std::printf("hc-cadconv: healed %d STEP writer split(s) (%d face(s) "
                  "folded back)", static_cast<int>(heal.healed.size()),
                  heal.removed);
      if (!heal.kept.empty())
        std::printf("; %d kept as the file has them (no valid single face)",
                    static_cast<int>(heal.kept.size()));
      std::printf("\n");
    }
  }

  // Faces the READER dropped, before any tessellation — the only cheap witness.
  const int n_step_faces = count_step_faces(reader);

  // PARTS, not free shapes: an assembly is ONE free shape whose components are
  // the real parts (walked here); a compound of loose bodies has no tree at all
  // and is exploded by solid below. Either way the import gets one object per
  // part instead of the whole scene welded into one mesh.
  std::vector<PartIn> parts_in;
  for (int i = 1; i <= labels.Length(); ++i)
  {
    const TDF_Label lab = labels.Value(i);
    xcaf_parts(shape_tool, lab, TopLoc_Location(), label_name(lab), parts_in);
  }

  const double ang = opts.ang_defl_deg * DEG2RAD;
  std::vector<UvRecord> uv_faces;
  std::vector<FaceRecord> orc_faces;
  std::vector<EdgeRecord> orc_edges;
  std::vector<VertRecord> orc_verts;   // the CAD 0-cells, one global list
  std::vector<SeamRecord> orc_seams;
  CloneSigs sigs;
  std::vector<std::string> sig_order;
  std::vector<PartOut> parts;       // per BODY block, in primitive order
  int n_skipped = 0, n_shape_faces = 0;
  int n_repaired = 0;                 // faces re-meshed over their holes
  TopTools_IndexedMapOfShape repair_done;

  // Seal one block: its edge oracle + the sidecar record.
  auto close_block = [&](const std::vector<TopoDS_Face> &faces, int f0,
                         const std::string &name, EdgeTally &ed, bool closed) {
    const int e0 = static_cast<int>(orc_edges.size());
    const int v0 = static_cast<int>(orc_verts.size());
    const Clock::time_point t_blk = Clock::now();
    if (!faces.empty())
    {
      // The block is the unit of INDEXING (the import slices every channel by
      // these counts), so the topology provision is sealed here too: the
      // block's 0-cells join the global verts[], its edges are read WITH the
      // block's face list so `edges[].f` can carry GLOBAL face indices, and
      // only now — once the block's edge records exist — can each face be
      // stamped with its wires as edges[] indices.
      const TopoDS_Shape shape = block_shape(faces);
      std::vector<VertRecord> vpts;
      TopTools_IndexedMapOfShape vmap;
      block_verts(shape, vpts, vmap);
      orc_verts.insert(orc_verts.end(), vpts.begin(), vpts.end());
      const EdgeOracle eo = edge_oracle(shape, &faces, f0, v0, &vmap);
      orc_edges.insert(orc_edges.end(), eo.recs.begin(), eo.recs.end());
      OSD_Parallel::For(0, static_cast<int>(faces.size()), [&](int j) {
        orc_faces[f0 + j].w = face_wires(faces[j], eo.recmap, e0);
      });
    }
    t_edges += secs_since(t_blk);
    // only a body meant to CLOSE can be torn — a sheet body's rim is not
    const int torn = closed ? tally_tears(ed) : 0;
    if (torn)
      std::printf("hc-cadconv: %s — tessellation is TORN at %d edge(s) "
                  "(the mesher did not stitch adjacent faces)\n",
                  name.empty() ? "?" : name.c_str(), torn);
    PartOut po;
    po.name = name;
    po.n = static_cast<int>(orc_faces.size()) - f0;
    po.ne = static_cast<int>(orc_edges.size()) - e0;
    po.nv = static_cast<int>(orc_verts.size()) - v0;
    po.torn = torn;
    parts.push_back(po);
    ed.clear();
  };


  t_transfer = secs_since(t_mark);
  const int NO_OWNER = INT_MIN;     // the python's `cur is None`
  for (const PartIn &part : parts_in)
  {
    t_mark = Clock::now();
    // explosion guard: floor the deflection at 2e-4 x the PART's extent — an
    // out-of-scale model must slow down to «coarser», never blow up to 42 GB
    const double part_floor = defl_floor_mm(part.shape);
    const double eff_lin = lin_mm > part_floor ? lin_mm : part_floor;
    if (eff_lin > lin_mm)
      std::printf("hc-cadconv: %s — deflection floored %.4g -> %.4g mm "
                  "(2e-4 x body extent)\n",
                  part.name.empty() ? "?" : part.name.c_str(), lin_mm, eff_lin);
    BRepMesh_IncrementalMesh(part.shape, eff_lin, Standard_False, ang,
                             Standard_True);
    t_mesh += secs_since(t_mark);
    t_mark = Clock::now();
    // [] = one body (or none) — the whole part is the block
    const std::vector<SolidOwner> owners =
        solid_owners(part.shape, tr, part.name);

    if (opts.refine_torn)
    {
      // BEFORE any record is built: a torn body is re-meshed on its own, so the
      // sidecars describe the triangulation that actually ships. Bodies never
      // share faces, so re-meshing one cannot disturb another.
      for (size_t k = 0; k < owners.size(); ++k)
      {
        if (!owners[k].closed)
          continue;   // a sheet body's open boundary is not a tear
        std::vector<TopoDS_Face> faces;
        for (int j = 1; j <= owners[k].faces.Extent(); ++j)
          faces.push_back(TopoDS::Face(owners[k].faces.FindKey(j)));
        if (body_tears(faces))
          refine_torn(owners[k].shape, faces, eff_lin, ang,
                      block_name(part.name, static_cast<int>(k), owners),
                      defl_floor_mm(owners[k].shape));
      }
      if (owners.empty() && has_solid(part.shape))
      {
        std::vector<TopoDS_Face> faces;
        for (TopExp_Explorer e0(part.shape, TopAbs_FACE); e0.More(); e0.Next())
          faces.push_back(TopoDS::Face(e0.Current()));
        if (body_tears(faces))
          refine_torn(part.shape, faces, eff_lin, ang, part.name,
                      defl_floor_mm(part.shape));
      }
    }
    // MESH REPAIR: after the last re-mesh, before any record reads the
    // triangulation — a face the mesher left with holes is closed from its own
    // boundary; every closed face is left exactly as it is
    n_repaired += repair_holed_faces(
        part.shape,
        [&](const TopoDS_Face &f) { return face_eid(eids, step_model, f); },
        repair_done);
    t_refine += secs_since(t_mark);
    t_mark = Clock::now();

    // every record of one face reads only that face: all of them at once, in
    // the traversal's order; the loop below only files them
    struct FaceWork
    {
      TopoDS_Face face;
      UvRecord uv;
      FaceRecord orc;
      std::string sig;
      std::vector<SeamRecord> seams;
    };
    std::vector<FaceWork> work;
    for (TopExp_Explorer ex(part.shape, TopAbs_FACE); ex.More(); ex.Next())
    {
      work.emplace_back();
      work.back().face = TopoDS::Face(ex.Current());
    }
    OSD_Parallel::For(0, static_cast<int>(work.size()), [&](int i) {
      FaceWork &w = work[static_cast<size_t>(i)];
      TopLoc_Location loc;
      const Handle(Poly_Triangulation) tri =
          BRep_Tool::Triangulation(w.face, loc);
      if (tri.IsNull() || tri->NbTriangles() == 0)
        return;                     // skipped below, with its report
      w.uv = face_uv_record(w.face, tri);
      w.orc = face_oracle(w.face, w.sig);
      w.seams = face_seams(w.face, 0);
    });

    int cur = NO_OWNER, f0 = static_cast<int>(orc_faces.size());
    std::vector<TopoDS_Face> blk;
    EdgeTally ed;                   // quantised triangle edges of THIS block
    for (FaceWork &w : work)
    {                               // SAME order as the glb writer's primitives
      const TopoDS_Face &face = w.face;
      ++n_shape_faces;
      const int own = owners.empty() ? 0 : owner_of(owners, face);
      if (cur != NO_OWNER && own != cur)
      {
        // body boundary: the traversal is untouched, the block simply ENDS
        // here — one object per body, order still the writer's
        close_block(blk, f0, block_name(part.name, cur, owners), ed,
                    block_closed(owners, cur, part.shape));
        f0 = static_cast<int>(orc_faces.size());
        blk.clear();
      }
      cur = own;
      TopLoc_Location loc;
      const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
      if (tri.IsNull() || tri->NbTriangles() == 0)
      {
        // The mesher produced NOTHING for this face (live p320: one offset
        // surface) -> RWGltf emits NO primitive for it. A sidecar record here
        // would SHIFT every later index and the import guards would drop both
        // channels whole — skip it in both. The contract is one record per
        // EMITTED primitive.
        ++n_skipped;
        report_lost_face(face, "the mesher made no triangles", eids, step_model);
        continue;
      }
      blk.push_back(face);
      tally_edges(tri, loc, ed);
      const int idx = static_cast<int>(orc_faces.size());
      uv_faces.push_back(std::move(w.uv));
      orc_faces.push_back(std::move(w.orc));
      clone_sig(w.sig, sigs, sig_order, idx);
      orc_faces.back().eid = face_eid(eids, step_model, face);
      for (SeamRecord &s : w.seams)
      {
        s.face = idx;
        orc_seams.push_back(std::move(s));
      }
    }
    const int last = cur == NO_OWNER ? 0 : cur;
    close_block(blk, f0, block_name(part.name, last, owners), ed,
                block_closed(owners, last, part.shape));
    t_records += secs_since(t_mark);
  }
  t_mark = Clock::now();
  if (n_skipped)
    std::printf("hc-cadconv: %d face(s) had no tessellation — skipped in "
                "sidecars\n", n_skipped);
  // a face the heal folded into its neighbour was not LOST by the reader
  const int kept_faces = n_step_faces - heal.removed;
  const int lost = n_step_faces ? (kept_faces - n_shape_faces > 0
                                       ? kept_faces - n_shape_faces : 0)
                                : 0;
  if (lost)
  {
    std::printf("hc-cadconv: %d of %d CAD face(s) were DROPPED BY THE READER "
                "(unbuildable surface) — bodies may be incomplete\n",
                lost, n_step_faces);
    report_dropped_faces(tr, step_model, lost);
  }
  t_records += secs_since(t_mark);
  t_mark = Clock::now();

  Outputs out;

  // Part sidecar: the free-shape boundaries of the SAME face traversal that
  // orders the glb primitives — contiguous blocks in primitive order. The
  // import slices prims + both other sidecars by these counts and builds ONE
  // OBJECT PER BODY. A zero-face part (all its faces skipped above) is KEPT so
  // the edge cursor stays aligned; the import skips it.
  {
    Json j;
    j.begin_obj();
    j.kv("v", 1);
    j.key("parts");
    j.begin_arr();
    for (const PartOut &p : parts)
    {
      j.begin_obj();
      j.kv("name", p.name);
      j.kv("n", p.n);
      j.kv("ne", p.ne);
      j.kv("nv", p.nv);
      j.kv("torn", p.torn);
      j.end_obj();
    }
    j.end_arr();
    j.kv("lost", lost);
    j.kv("untessellated", n_skipped);
    if (n_repaired)                   // absent = none (older output)
      j.kv("repaired", n_repaired);
    j.end_obj();
    write_sidecar(out, glb_path + ".parts.json", j);
  }

  write_uv_sidecar(out, glb_path, uv_faces);
  write_oracle_sidecar(out, glb_path, orc_faces, orc_edges, orc_verts, orc_seams,
                       sigs, sig_order, heal);
  t_sidecars = secs_since(t_mark);
  t_mark = Clock::now();

  RWGltf_CafWriter writer(TCollection_AsciiString(out.stage(glb_path).c_str()),
                          Standard_True);       // True = binary .glb
  writer.SetMergeFaces(Standard_False);         // PIN: one primitive per CAD face
  // unit-abstract: OCC mm -> AUTHOR units (mm-file: x1, metre-declared:
  // x0.001) — same factor as ORACLE_SCALE so sidecars == primitives. The doc's
  // length unit (set above) is what Perform actually honors; this converter
  // set is kept consistent with it.
  writer.ChangeCoordinateSystemConverter().SetInputLengthUnit(1.0 / unit_mm);
  // PIN: identity coordinate frame — the third pin is simply not touching the
  // converter's default input/output orientation.

  TColStd_IndexedDataMapOfStringString file_info;
  if (!writer.Perform(doc, file_info, Message_ProgressRange()))
    throw std::runtime_error("glb write failed: " + glb_path);
  out.publish();
  t_glb = secs_since(t_mark);
  std::printf("hc-cadconv: timing — read %.1f s, transfer %.1f s, mesh %.1f s, "
              "refine %.1f s, records %.1f s (edges %.1f s), sidecars %.1f s, "
              "glb %.1f s; total %.1f s\n", t_read, t_transfer, t_mesh, t_refine,
              t_records, t_edges, t_sidecars, t_glb, secs_since(t_start));
  // every output is closed and in place: taking the document and the B-rep apart
  // piece by piece buys nothing in a process that ends here
  std::printf("hc-cadconv: %d free shape(s) -> %s\n", labels.Length(),
              glb_path.c_str());
  std::fflush(nullptr);
  std::_Exit(0);
}
