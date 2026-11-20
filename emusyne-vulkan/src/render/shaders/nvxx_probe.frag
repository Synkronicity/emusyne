#version 450
layout(input_attachment_index=0,set=0,binding=0) uniform subpassInput target_pixel;
layout(location=0) out vec4 out_color;
void main(){out_color=subpassLoad(target_pixel)+vec4(64.0/255.0);}
