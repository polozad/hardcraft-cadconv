// The 2D curves OCCT's shape repair needs, computed ahead on all cores.
#pragma once

// Call BEFORE the first STEP reader is made (it takes the repair's place in OCCT's
// operator table).
void compute_pcurves_ahead();
