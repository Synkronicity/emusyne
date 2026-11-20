#version 450
void main(){
    uint corner=uint(gl_VertexIndex)%3u;
    gl_Position=vec4(corner==1u?3.0:-1.0,corner==2u?3.0:-1.0,0.0,1.0);
}
