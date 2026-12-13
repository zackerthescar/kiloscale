#version 450
layout(triangles) in;
layout(triangle_strip, max_vertices = 4) out;
in gl_PerVertex { vec4 gl_Position; } gl_in[];
out gl_PerVertex { vec4 gl_Position; };
layout(location = 0) in vec4 vi0[];
layout(location = 0) out vec4 vo0;
layout(location = 1) in vec4 vi1[];
layout(location = 1) out vec4 vo1;
layout(location = 2) in vec4 vi2[];
layout(location = 2) out vec4 vo2;
layout(location = 3) in vec4 vi3[];
layout(location = 3) out vec4 vo3;
layout(location = 4) in vec4 vi4[];
layout(location = 4) out vec4 vo4;
layout(location = 5) in vec4 vi5[];
layout(location = 5) out vec4 vo5;
layout(location = 6) in vec4 vi6[];
layout(location = 6) out vec4 vo6;
layout(location = 7) in vec4 vi7[];
layout(location = 7) out vec4 vo7;
layout(location = 8) in vec4 vi8[];
layout(location = 8) out vec4 vo8;
layout(location = 9) in vec4 vi9[];
layout(location = 9) out vec4 vo9;
layout(location = 10) in vec4 vi10[];
layout(location = 10) out vec4 vo10;
layout(location = 11) in vec4 vi11[];
layout(location = 11) out vec4 vo11;
layout(location = 12) in vec4 vi12[];
layout(location = 12) out vec4 vo12;
layout(location = 13) in vec4 vi13[];
layout(location = 13) out vec4 vo13;
layout(location = 14) in vec4 vi14[];
layout(location = 14) out vec4 vo14;
layout(location = 15) in vec4 vi15[];
layout(location = 15) out vec4 vo15;
void emit(int a, vec4 p, vec4 v0, vec4 v1, vec4 v2, vec4 v3, vec4 v4, vec4 v5, vec4 v6, vec4 v7, vec4 v8, vec4 v9, vec4 v10, vec4 v11, vec4 v12, vec4 v13, vec4 v14, vec4 v15) {
  gl_Position = p;
  vo0 = v0;
  vo1 = v1;
  vo2 = v2;
  vo3 = v3;
  vo4 = v4;
  vo5 = v5;
  vo6 = v6;
  vo7 = v7;
  vo8 = v8;
  vo9 = v9;
  vo10 = v10;
  vo11 = v11;
  vo12 = v12;
  vo13 = v13;
  vo14 = v14;
  vo15 = v15;
  EmitVertex();
}
void main() {
  vec2 q0 = gl_in[0].gl_Position.xy / gl_in[0].gl_Position.w;
  vec2 q1 = gl_in[1].gl_Position.xy / gl_in[1].gl_Position.w;
  vec2 q2 = gl_in[2].gl_Position.xy / gl_in[2].gl_Position.w;
  float d01 = dot(q1 - q0, q1 - q0), d12 = dot(q2 - q1, q2 - q1), d02 = dot(q2 - q0, q2 - q0);
  int ip = 2, ia = 0, ib = 1;
  if (d12 >= d01 && d12 >= d02) { ip = 0; ia = 1; ib = 2; }
  else if (d02 >= d01 && d02 >= d12) { ip = 1; ia = 0; ib = 2; }
  emit(0, gl_in[ia].gl_Position, vi0[ia], vi1[ia], vi2[ia], vi3[ia], vi4[ia], vi5[ia], vi6[ia], vi7[ia], vi8[ia], vi9[ia], vi10[ia], vi11[ia], vi12[ia], vi13[ia], vi14[ia], vi15[ia]);
  emit(0, gl_in[ip].gl_Position, vi0[ip], vi1[ip], vi2[ip], vi3[ip], vi4[ip], vi5[ip], vi6[ip], vi7[ip], vi8[ip], vi9[ip], vi10[ip], vi11[ip], vi12[ip], vi13[ip], vi14[ip], vi15[ip]);
  emit(0, gl_in[ia].gl_Position + gl_in[ib].gl_Position - gl_in[ip].gl_Position, vi0[ia] + vi0[ib] - vi0[ip], vi1[ia] + vi1[ib] - vi1[ip], vi2[ia] + vi2[ib] - vi2[ip], vi3[ia] + vi3[ib] - vi3[ip], vi4[ia] + vi4[ib] - vi4[ip], vi5[ia] + vi5[ib] - vi5[ip], vi6[ia] + vi6[ib] - vi6[ip], vi7[ia] + vi7[ib] - vi7[ip], vi8[ia] + vi8[ib] - vi8[ip], vi9[ia] + vi9[ib] - vi9[ip], vi10[ia] + vi10[ib] - vi10[ip], vi11[ia] + vi11[ib] - vi11[ip], vi12[ia] + vi12[ib] - vi12[ip], vi13[ia] + vi13[ib] - vi13[ip], vi14[ia] + vi14[ib] - vi14[ip], vi15[ia] + vi15[ib] - vi15[ip]);
  emit(0, gl_in[ib].gl_Position, vi0[ib], vi1[ib], vi2[ib], vi3[ib], vi4[ib], vi5[ib], vi6[ib], vi7[ib], vi8[ib], vi9[ib], vi10[ib], vi11[ib], vi12[ib], vi13[ib], vi14[ib], vi15[ib]);
  EndPrimitive();
}
