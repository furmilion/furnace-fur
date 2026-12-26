// Curve-shape analyzer for the Roland GP TV envelope rates.
//
// For every rate byte it simulates reference ramps with the exact chip math
// (speed.inc, extracted from the shipped GUI code), records the trajectory and
// derives:
//   - settle time (band criterion, same as the editor's captions),
//   - t10/t50/t90/t99: times to cross 10/50/90/99% of the way,
//   - shape90 = t50/t90 (0.301 = pure exponential, 0.556 = pure linear),
//     measured on three ramps: full 0->255, release-like 127->0 and
//     decay-like 255->64,
//   - the decoded hardware grid: clock tap (write period) + shift field.
//
// Output: env_shape.csv (metrics), env_traj.csv (normalized trajectories for
// chart.py), plus a human-readable summary on stdout.
//
// build & run:
//   cd test/gp
//   python3 extract_speed.py
//   g++ -O2 -std=c++14 -o env_shape env_shape.cpp && ./env_shape
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

#include "speed.inc"

// one ramp: returns settle iters, fills t50/t99, moves; keeps the trajectory
static int simRamp(unsigned char rate, unsigned char from, unsigned char to,
                   double* t50, double* t90, double* t99, int* moves,
                   std::vector<int>* traj) {
  const GpTvShape sh=gpTvShape(rate);
  const int band=gpSettleBand(rate);
  const int initL=from<<7, targetL=to<<7;
  const int range=targetL-initL;
  if (traj) { traj->clear(); traj->push_back(initL); }
  int level=initL, settle=-1;
  *t50=*t90=*t99=-1; *moves=0;
  for (int tv=0;tv<GP_ENV_MAX_ITER;tv++) {
    int prev=level;
    level=gpTvStep(level,to,sh,tv); // raw target!
    if (traj) traj->push_back(level);
    if (level!=prev) (*moves)++;
    double f=(level-initL)/(double)range;
    if (*t50<0 && f>=0.50) *t50=tv;
    if (*t90<0 && f>=0.90) *t90=tv;
    if (*t99<0 && f>=0.99) *t99=tv;
    if (abs(level-targetL)<=band) { settle=tv+1; break; }
    if (level==initL && tv>=(1<<16)) { settle=-1; break; } // frozen
  }
  return settle==0?-2:settle;
}

int main() {
  FILE* fm=fopen("env_shape.csv","w");
  FILE* ft=fopen("env_traj.csv","w");
  fprintf(fm,"rate,branch,clock,write_period,shift,settle_iters,settle_s,"
             "t10,t50,t90,t99,shape90,shape90_rel,shape90_dec,moves,avg_step\n");
  fprintf(ft,"rate,frac,level\n");

  // gridS[clock][shift] = settle seconds on the full ramp
  double gridS[5][16];
  for (auto& r:gridS) for (double& v:r) v=-1.0;

  for (int rate=0;rate<256;rate++) {
    unsigned char r=(unsigned char)rate;
    GpTvShape sh=gpTvShape(r);
    const bool linearBranch=(rate<0xb0); // gpLib exponential flag = constant-speed
    const int shift=linearBranch?sh.shiftShaped:sh.shiftLinear;
    const int clock=sh.clock;
    static const int periods[5]={4,16,64,128,1}; // writeMask+1 per clock; 4 = every frame
    const int writePeriod=periods[clock&3|(clock==4?4:0)];

    std::vector<int> traj;
    double t50,t90,t99;
    int moves;
    int settle=simRamp(r,0,255,&t50,&t90,&t99,&moves,&traj);

    double t10=-1;
    for (size_t i=1;i<traj.size();i++) {
      if (t10<0 && (traj[i]-(0<<7))/32640.0>=0.10) { t10=(double)(i-1); break; }
    }

    if (settle<0) {
      fprintf(fm,"%02X,%s,%d,%d,%d,-1,,,,,,,,,\n",rate,linearBranch?"lin":"exp",
              clock,writePeriod,shift);
      for (int i=0;i<=64;i++) fprintf(ft,"%02X,%.4f,%.4f\n",rate,i/64.0,0.0);
      continue;
    }

    // extra ramps: release-like 127->0, decay-like 255->64
    double r50,r90,r99,d50,d90,d99;
    int rm,dm;
    simRamp(r,127,0,&r50,&r90,&r99,&rm,NULL);
    simRamp(r,255,64,&d50,&d90,&d99,&dm,NULL);
    double shape90=(t90>0)?t50/t90:-1;
    double shapeRel=(r90>0)?r50/r90:-1;
    double shapeDec=(d90>0)?d50/d90:-1;
    double avgStep=moves?(32640.0/moves):0;

    fprintf(fm,"%02X,%s,%d,%d,%d,%d,%.6f,%.0f,%.0f,%.0f,%.0f,%.4f,%.4f,%.4f,%d,%.3f\n",
      rate,linearBranch?"lin":"exp",clock,writePeriod,shift,settle,settle/33103.4,
      t10,t50,t90,t99,shape90,shapeRel,shapeDec,moves,avgStep);

    for (int i=0;i<=64;i++) {
      size_t idx=(size_t)((i/64.0)*(settle-1));
      double f=traj[idx]/32640.0;
      fprintf(ft,"%02X,%.4f,%.4f\n",rate,i/64.0,f);
    }

    if (!linearBranch && shift>=0 && shift<16 && clock>=0 && clock<5)
      gridS[clock][shift]=settle/33103.4;
  }
  fclose(fm);
  fclose(ft);

  // ---- summary: grid model check (columns in letter order B,C,D,E,F = clock 4,0,1,2,3)
  static const int order[5]={4,0,1,2,3};
  static const char* names[5]={"B/1frm ","C/4frm ","D/16frm","E/64frm","F/128fm"};
  printf("clock ratios at equal shift (expect 1:4:16:64:128):\n");
  for (int s=0;s<16;s++) {
    if (gridS[4][s]<=0) continue;
    printf("  shift %2d:",s);
    for (int k=0;k<5;k++) {
      int c=order[k];
      printf(" %s=%.4fs(x%6.1f)",names[k],gridS[c][s],gridS[c][s]/gridS[4][s]);
    }
    printf("\n");
  }

  // ---- shape summary per low nibble (clock B)
  printf("\nshape90 = t50/t90 (0.301=pure exponential, 0.556=pure linear)\n");
  printf("  nib  shift |  full 0->255 | rel 127->0  | dec 255->64 | writes@B\n");
  for (int n=0;n<16;n++) {
    unsigned char r=(unsigned char)(0xb0|n);
    double t50,t90,t99; int mv;
    int settle=simRamp(r,0,255,&t50,&t90,&t99,&mv,NULL);
    double r50,r90,r99; int rm;
    simRamp(r,127,0,&r50,&r90,&r99,&rm,NULL);
    double d50,d90,d99; int dm;
    simRamp(r,255,64,&d50,&d90,&d99,&dm,NULL);
    printf("  n%02d  sh%2d  |  %.3f       |  %.3f      |  %.3f      | %d\n",
      n,(10-n)&15,
      (t90>0)?t50/t90:-1.0,(r90>0)?r50/r90:-1.0,(d90>0)?d50/d90:-1.0,settle);
  }

  printf("\nwrote env_shape.csv, env_traj.csv\n");
  return 0;
}
