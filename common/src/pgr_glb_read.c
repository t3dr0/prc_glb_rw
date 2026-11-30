/* Copyright (C) 2026 Ian Curington, Thames 3D Research

    prc_glb_rw is free software: you can redistribute it and/or modify it
    under the terms of the GNU Affero General Public License as published by
    the Free Software Foundation, either version 3 of the License, or (at
    your option) any later version.

    prc_glb_rw is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero
    General Public License for more details.

    You should have received a copy of the GNU Affero General Public License
    along with prc_glb_rw. If not, see <https://www.gnu.org/licenses/>.
*/

/* glTF 2.0 into the neutral scene.

   cgltf parses the file and loads its buffers, from the GLB's BIN chunk,
   from files beside a .gltf, or from data URIs, and checks that accessors
   stay within their buffers. This file turns what cgltf gives into the
   neutral scene:

     - each material's PBR factors, and its base colour texture: the PNG
       or JPEG bytes as the file holds them, from a buffer view, a data URI
       or a file beside the glTF, with the sampler's wrap modes. Its
       KHR_texture_transform is baked into the texture coordinates of each
       primitive that uses the material. Other textures (normal,
       occlusion, emissive, metallic-roughness) are skipped with a warning;
     - each mesh's primitives: positions, and when present NORMAL,
       TEXCOORD_0 and COLOR_0, read through cgltf's accessor unpacking,
       which handles strides, normalised integers and sparse accessors;
       strips and fans triangulated in glTF's own order, line strips and
       loops split into segments, triangles and segments that repeat a
       vertex dropped;
     - each node's local matrix, mesh and children, and the scene's roots.

   A KHR_draco_mesh_compression primitive is decoded through draco_shim.h
   when the build has Draco, and its decoded points and triangles replace
   the accessors' (decode_draco). Without Draco, its uncompressed copy is
   read if it has one; otherwise it is refused with PGR_ERR_UNSUPPORTED.

   Points, skins, animations, morph targets, cameras and lights are skipped
   with one warning per kind. A file that requires an extension this code
   does not handle is refused with PGR_ERR_UNSUPPORTED.

   Before cgltf loads or validates anything, every size the JSON gives is
   checked here with sums that cannot wrap (check_layout): cgltf_validate
   does the same sums unchecked (CVE-2026-32845, and the same pattern for
   accessors and buffer views), so a crafted file could otherwise make it
   read far outside a buffer. External buffers are found with
   model_path_resolve, which never leaves the glTF's folder, and loaded
   here rather than by cgltf; so are image files. An image is used only if
   pgr_image_info accepts it, which bounds its bytes and its pixels. */

#include "pgr_glb.h"
#include "draco_shim.h"
#include "pgr_image.h"
#include "pgr_math.h"
#include "model_path.h"

#include "cgltf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Required extensions the reader accepts. Each loses only appearance that
   PRC cannot carry or that later steps approximate. Where something is
   dropped, lost names it, and reading the file says so once. Where
   placeholder textures stand in for what would be dropped, placeheld says
   what happens instead. */
static const struct
{
    const char *name;
    const char *lost;        /* NULL: nothing dropped (handled or approximated) */
    const char *placeheld;   /* NULL: placeholders change nothing */
} accepted_required[] = {
    { "KHR_texture_transform", NULL, NULL },
    { "KHR_materials_unlit", NULL, NULL },
    { "KHR_materials_transmission", "transparency through the surface", NULL },
    { "KHR_materials_specular", "specular strength and colour", NULL },
    { "KHR_materials_sheen", "the sheen layer of cloth-like surfaces", NULL },
    /* A texture whose only image is WebP is skipped, or given a placeholder,
       with its own warning (load_texture); textures with a PNG or JPEG image
       are read as usual. */
    { "EXT_texture_webp", "textures with only a WebP image",
      "textures with only a WebP image get a 1 x 1 grey placeholder" }
};

static const char *
result_text(cgltf_result r)
{
    switch (r)
    {
    case cgltf_result_data_too_short:
        return "the file is too short";
    case cgltf_result_unknown_format:
        return "not a glTF file";
    case cgltf_result_invalid_json:
        return "invalid JSON";
    case cgltf_result_invalid_gltf:
        return "invalid glTF";
    case cgltf_result_invalid_options:
        return "invalid options";
    case cgltf_result_file_not_found:
        return "file not found";
    case cgltf_result_io_error:
        return "read error";
    case cgltf_result_out_of_memory:
        return "out of memory";
    case cgltf_result_legacy_gltf:
        return "glTF 1.0, which is not supported";
    default:
        return "unknown error";
    }
}

/* The file name without its directory or extension, into buf. */
static void
file_stem(const char *path, char *buf, size_t size)
{
    const char *base = path;
    const char *p;
    size_t n;

    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    n = strlen(base);
    p = strrchr(base, '.');
    if (p != NULL && p != base)
        n = (size_t)(p - base);
    if (n >= size)
        n = size - 1;
    memcpy(buf, base, n);
    buf[n] = '\0';
}

static int
check_required_extensions(const cgltf_data *data, int placeholder, pgr_messages *msg)
{
    cgltf_size i, k;

    for (i = 0; i < data->extensions_required_count; i++)
    {
        const char *ext = data->extensions_required[i];
        int accepted = 0;

        if (strcmp(ext, "KHR_draco_mesh_compression") == 0)
        {
            if (ds_available())
                continue;
            pgr_error(msg, "the file uses KHR_draco_mesh_compression, which this build does not "
                      "read: configure prc_glb_rw with -DPRC_GLB_WITH_DRACO=ON");
            return PGR_ERR_UNSUPPORTED;
        }
        for (k = 0; k < sizeof(accepted_required) / sizeof(accepted_required[0]); k++)
            if (strcmp(ext, accepted_required[k].name) == 0)
            {
                accepted = 1;
                if (placeholder && accepted_required[k].placeheld != NULL)
                    pgr_warn(msg, "the file requires %s; %s", ext, accepted_required[k].placeheld);
                else if (accepted_required[k].lost != NULL)
                    pgr_warn(msg, "the file requires %s; its effect (%s) is left out", ext,
                             accepted_required[k].lost);
            }
        if (!accepted)
        {
            pgr_error(msg, "the file requires the extension %s, which is not supported", ext);
            return PGR_ERR_UNSUPPORTED;
        }
    }
    return PGR_OK;
}

/* The largest accessor with no buffer view (all zeros, perhaps with sparse
   values) the reader accepts: such an accessor costs memory without the
   file having to be large. */
#define PGR_MAX_VIEWLESS_ELEMENTS (1u << 24)

static int
fits(cgltf_size offset, cgltf_size size, cgltf_size limit)
{
    return offset <= limit && size <= limit - offset;
}

/* offset + stride * (count - 1) + element <= limit, without wrapping. */
static int
strided_fits(cgltf_size offset, cgltf_size stride, cgltf_size count, cgltf_size element,
             cgltf_size limit)
{
    if (count == 0)
        return offset <= limit;
    if (!fits(offset, element, limit))
        return 0;
    if (count == 1)
        return 1;
    if (stride == 0)
        return 0;
    return (limit - offset - element) / stride >= count - 1;
}

/* The most bytes a base64 data URI's payload can decode to, or 0 when uri
   is not a data URI. */
static cgltf_size
data_uri_capacity(const char *uri)
{
    const char *comma;

    if (strncmp(uri, "data:", 5) != 0)
        return 0;
    comma = strchr(uri, ',');
    if (comma == NULL)
        return 0;
    return (strlen(comma + 1) / 4) * 3 + 3;
}

/* Every size in the JSON against what it refers to, and glTF's limits on
   strides and alignment, before cgltf's own unchecked sums see them. */
static int
check_layout(const cgltf_data *data, pgr_messages *msg)
{
    cgltf_size i;

    for (i = 0; i < data->buffers_count; i++)
    {
        const cgltf_buffer *b = &data->buffers[i];

        if (b->uri != NULL && strncmp(b->uri, "data:", 5) == 0 && b->size > data_uri_capacity(b->uri))
        {
            pgr_error(msg, "buffer %u claims more bytes than its data URI holds", (unsigned)i);
            return PGR_ERR_PARSE;
        }
    }

    for (i = 0; i < data->buffer_views_count; i++)
    {
        const cgltf_buffer_view *v = &data->buffer_views[i];

        if (v->buffer == NULL || !fits(v->offset, v->size, v->buffer->size)
            || (v->stride != 0 && (v->stride < 4 || v->stride > 252 || v->stride % 4 != 0)))
        {
            pgr_error(msg, "buffer view %u does not fit its buffer or has an invalid stride", (unsigned)i);
            return PGR_ERR_PARSE;
        }
    }

    for (i = 0; i < data->accessors_count; i++)
    {
        const cgltf_accessor *a = &data->accessors[i];
        cgltf_size comp = cgltf_component_size(a->component_type);
        cgltf_size elem = cgltf_calc_size(a->type, a->component_type);
        int ok = comp != 0 && elem != 0 && a->count <= 0xffffffffu;

        if (ok && a->buffer_view != NULL)
            ok = a->offset % comp == 0 && (a->buffer_view->offset + a->offset) % comp == 0
                 && a->stride % comp == 0 && a->stride >= elem
                 && strided_fits(a->offset, a->stride, a->count, elem, a->buffer_view->size);
        else if (ok)
            ok = a->count <= PGR_MAX_VIEWLESS_ELEMENTS;
        if (ok && a->is_sparse)
        {
            const cgltf_accessor_sparse *s = &a->sparse;
            cgltf_size icomp = cgltf_component_size(s->indices_component_type);

            ok = s->count <= a->count && s->indices_buffer_view != NULL && s->values_buffer_view != NULL
                 && (s->indices_component_type == cgltf_component_type_r_8u
                     || s->indices_component_type == cgltf_component_type_r_16u
                     || s->indices_component_type == cgltf_component_type_r_32u)
                 && strided_fits(s->indices_byte_offset, icomp, s->count, icomp, s->indices_buffer_view->size)
                 && strided_fits(s->values_byte_offset, elem, s->count, elem, s->values_buffer_view->size);
        }
        if (!ok)
        {
            pgr_error(msg, "accessor %u does not fit its buffer view", (unsigned)i);
            return PGR_ERR_PARSE;
        }
    }
    return PGR_OK;
}

/* Load each buffer kept in a file beside the .gltf, found by
   model_path_resolve so that its name cannot lead outside the glTF's
   folder. cgltf then sees the buffers as loaded and leaves them alone. */
static int
load_external_buffers(cgltf_data *data, const char *gltf_path, pgr_messages *msg)
{
    cgltf_size i;

    for (i = 0; i < data->buffers_count; i++)
    {
        cgltf_buffer *b = &data->buffers[i];
        char note[1024];
        char *uri, *file = NULL;
        FILE *f;
        void *bytes;
        int r;

        if (b->data != NULL || b->uri == NULL || strncmp(b->uri, "data:", 5) == 0)
            continue;
        uri = pgr_strdup(b->uri);
        if (uri == NULL)
            return PGR_ERR_NOMEM;
        /* cgltf keeps strings as the JSON wrote them: undo the JSON
           escapes, then the URI's percent-encoding. */
        cgltf_decode_string(uri);
        cgltf_decode_uri(uri);
        r = model_path_resolve(gltf_path, uri, &file, note, sizeof(note));
        free(uri);
        if (r == MODEL_PATH_NO_MEMORY)
            return PGR_ERR_NOMEM;
        if (r == MODEL_PATH_NOT_FOUND)
        {
            pgr_error(msg, "buffer %u: %s", (unsigned)i, note);
            return PGR_ERR_PARSE;
        }
        if (r == MODEL_PATH_SUBSTITUTED)
            pgr_warn(msg, "buffer %u: %s", (unsigned)i, note);

        /* Only the bytes the buffer declares are read; a shorter file is
           refused, so the allocation never exceeds the file. */
        f = fopen(file, "rb");
        bytes = malloc(b->size ? b->size : 1);
        if (f == NULL || bytes == NULL || (b->size > 0 && fread(bytes, 1, b->size, f) != b->size))
        {
            if (f != NULL)
                fclose(f);
            free(bytes);
            pgr_error(msg, "buffer %u: cannot read %u bytes from %s", (unsigned)i, (unsigned)b->size, file);
            free(file);
            return bytes == NULL ? PGR_ERR_NOMEM : PGR_ERR_PARSE;
        }
        fclose(f);
        free(file);
        b->data = bytes;
        b->data_free_method = cgltf_data_free_method_memory_free;
    }
    return PGR_OK;
}

/* cgltf keeps names as the JSON wrote them, escapes and all; decode them in
   place before they are copied into the scene. */
static void
decode_names(cgltf_data *data)
{
    cgltf_size i;

    for (i = 0; i < data->nodes_count; i++)
        if (data->nodes[i].name != NULL)
            cgltf_decode_string(data->nodes[i].name);
    for (i = 0; i < data->meshes_count; i++)
        if (data->meshes[i].name != NULL)
            cgltf_decode_string(data->meshes[i].name);
    for (i = 0; i < data->materials_count; i++)
        if (data->materials[i].name != NULL)
            cgltf_decode_string(data->materials[i].name);
    for (i = 0; i < data->scenes_count; i++)
        if (data->scenes[i].name != NULL)
            cgltf_decode_string(data->scenes[i].name);
    for (i = 0; i < data->textures_count; i++)
        if (data->textures[i].name != NULL)
            cgltf_decode_string(data->textures[i].name);
    for (i = 0; i < data->images_count; i++)
        if (data->images[i].name != NULL)
            cgltf_decode_string(data->images[i].name);
}

/* The material's base colour texture: the metallic-roughness model's, or
   failing that the old specular-glossiness extension's diffuse texture. */
static const cgltf_texture_view *
base_view(const cgltf_material *cm)
{
    if (cm == NULL)
        return NULL;
    if (cm->has_pbr_metallic_roughness && cm->pbr_metallic_roughness.base_color_texture.texture != NULL)
        return &cm->pbr_metallic_roughness.base_color_texture;
    if (cm->has_pbr_specular_glossiness && cm->pbr_specular_glossiness.diffuse_texture.texture != NULL)
        return &cm->pbr_specular_glossiness.diffuse_texture;
    return NULL;
}

static int
base64_value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+' || c == '-')
        return 62;
    if (c == '/' || c == '_')
        return 63;
    return -1;
}

/* A base64 data URI's payload. The output can be no longer than three
   quarters of the URI, so the URI bounds the allocation. */
static int
decode_data_uri(const char *uri, uint8_t **out, size_t *size)
{
    const char *comma = strchr(uri, ',');
    const char *p;
    uint8_t *b;
    size_t n = 0;
    unsigned acc = 0;
    int bits = 0;

    *out = NULL;
    *size = 0;
    if (comma == NULL || comma - uri < 7 || strncmp(comma - 7, ";base64", 7) != 0)
        return PGR_ERR_PARSE;
    if (strlen(comma + 1) / 4 * 3 > PGR_MAX_IMAGE_BYTES + 3)
        return PGR_ERR_PARSE;
    b = (uint8_t *)malloc(strlen(comma + 1) / 4 * 3 + 3);
    if (b == NULL)
        return PGR_ERR_NOMEM;
    for (p = comma + 1; *p != '\0' && *p != '='; p++)
    {
        int v = base64_value(*p);

        if (v < 0)
        {
            free(b);
            return PGR_ERR_PARSE;
        }
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            b[n++] = (uint8_t)(acc >> bits);
        }
    }
    *out = b;
    *size = n;
    return PGR_OK;
}

/* An image file named by uri, found beside the glTF by model_path_resolve
   and read whole, unless it is larger than any image accepted. */
static int
read_image_file(const char *gltf_path, const char *raw_uri, unsigned index, uint8_t **out,
                size_t *size, pgr_messages *msg)
{
    char note[1024];
    char *uri, *file = NULL;
    FILE *f;
    long length;
    int r, st = PGR_OK;

    *out = NULL;
    *size = 0;
    uri = pgr_strdup(raw_uri);
    if (uri == NULL)
        return PGR_ERR_NOMEM;
    cgltf_decode_string(uri);
    cgltf_decode_uri(uri);
    r = model_path_resolve(gltf_path, uri, &file, note, sizeof(note));
    free(uri);
    if (r == MODEL_PATH_NO_MEMORY)
        return PGR_ERR_NOMEM;
    if (r == MODEL_PATH_NOT_FOUND)
    {
        pgr_warn(msg, "image %u: %s", index, note);
        return PGR_ERR_PARSE;
    }
    if (r == MODEL_PATH_SUBSTITUTED)
        pgr_warn(msg, "image %u: %s", index, note);

    f = fopen(file, "rb");
    if (f == NULL || fseek(f, 0, SEEK_END) != 0 || (length = ftell(f)) < 0
        || (unsigned long)length > PGR_MAX_IMAGE_BYTES || fseek(f, 0, SEEK_SET) != 0)
    {
        pgr_warn(msg, "image %u: cannot read %s, or it is larger than %u bytes", index, file,
                 (unsigned)PGR_MAX_IMAGE_BYTES);
        st = PGR_ERR_PARSE;
    }
    else
    {
        *out = (uint8_t *)malloc(length > 0 ? (size_t)length : 1);
        if (*out == NULL)
            st = PGR_ERR_NOMEM;
        else if (fread(*out, 1, (size_t)length, f) != (size_t)length)
        {
            pgr_warn(msg, "image %u: cannot read %s", index, file);
            free(*out);
            *out = NULL;
            st = PGR_ERR_PARSE;
        }
        else
            *size = (size_t)length;
    }
    if (f != NULL)
        fclose(f);
    free(file);
    return st;
}

static int
wrap_mode(cgltf_wrap_mode w)
{
    return w == cgltf_wrap_mode_clamp_to_edge ? PGR_WRAP_CLAMP
         : w == cgltf_wrap_mode_mirrored_repeat ? PGR_WRAP_MIRROR
         : PGR_WRAP_REPEAT;
}

/* A 1 x 1 RGB PNG of grey (128, 128, 128): the image given to a texture
   whose own image cannot be used, when placeholders are asked for. */
static const uint8_t placeholder_png[69] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44,
    0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90,
    0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x68,
    0x68, 0x68, 0x00, 0x00, 0x03, 0x04, 0x01, 0x81, 0x75, 0x2e, 0x01, 0xbc, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
};

/* Add a scene texture for glTF texture ct holding placeholder_png, keeping
   ct's name and sampler; *index is the new texture. */
static int
add_placeholder_texture(const cgltf_texture *ct, pgr_scene *scene, int *index)
{
    uint8_t *bytes = (uint8_t *)malloc(sizeof(placeholder_png));
    pgr_texture *t;
    int i;

    if (bytes == NULL)
        return PGR_ERR_NOMEM;
    memcpy(bytes, placeholder_png, sizeof(placeholder_png));
    i = pgr_scene_add_texture(scene, ct->name != NULL ? ct->name
                              : ct->image != NULL ? ct->image->name : NULL, &t);
    if (i < 0)
    {
        free(bytes);
        return PGR_ERR_NOMEM;
    }
    t->bytes = bytes;
    t->size = sizeof(placeholder_png);
    t->mime = PGR_IMAGE_PNG;
    if (ct->sampler != NULL)
    {
        t->wrap_s = wrap_mode(ct->sampler->wrap_s);
        t->wrap_t = wrap_mode(ct->sampler->wrap_t);
    }
    *index = i;
    return PGR_OK;
}

/* Add glTF texture ct to the scene the first time a material uses it:
   *index is its scene texture, or -1 when it cannot be used, which is
   reported once here and leaves the material untextured; with placeholder
   set, such a texture gets placeholder_png instead, also reported. map
   holds what was found for each glTF texture, -2 for not yet tried. */
static int
load_texture(const cgltf_data *data, const cgltf_texture *ct, const char *gltf_path, int *map,
             pgr_scene *scene, int placeholder, int *index, pgr_messages *msg)
{
    cgltf_size ti = cgltf_texture_index(data, ct);
    const cgltf_image *im = ct->image;
    uint8_t *bytes = NULL;
    const uint8_t *view_bytes = NULL;
    size_t size = 0;
    unsigned ii;
    uint32_t w, h;
    int mime = 0, st = PGR_OK, i;
    pgr_texture *t;

    if (map[ti] != -2)
    {
        *index = map[ti];
        return PGR_OK;
    }
    map[ti] = *index = -1;
    if (im == NULL)
    {
        pgr_warn(msg, "texture %u has no PNG or JPEG image (only %s); %s", (unsigned)ti,
                 ct->has_webp ? "a WebP one" : ct->has_basisu ? "a KTX2 one" : "none at all",
                 placeholder ? "a 1 x 1 grey placeholder is used, keeping its texture coordinates"
                             : "it is skipped");
        if (placeholder)
        {
            st = add_placeholder_texture(ct, scene, index);
            if (st == PGR_OK)
                map[ti] = *index;
            return st;
        }
        return PGR_OK;
    }
    ii = (unsigned)cgltf_image_index(data, im);
    if (im->buffer_view != NULL)
    {
        /* check_layout has made sure the view lies within its buffer. */
        if (im->buffer_view->buffer->data != NULL)
        {
            view_bytes = (const uint8_t *)im->buffer_view->buffer->data + im->buffer_view->offset;
            size = im->buffer_view->size;
        }
    }
    else if (im->uri != NULL && strncmp(im->uri, "data:", 5) == 0)
        st = decode_data_uri(im->uri, &bytes, &size);
    else if (im->uri != NULL)
        st = read_image_file(gltf_path, im->uri, ii, &bytes, &size, msg);
    if (st == PGR_ERR_NOMEM)
        return st;
    if (bytes != NULL)
        view_bytes = bytes;
    st = view_bytes != NULL ? pgr_image_info(view_bytes, size, &mime, &w, &h) : PGR_ERR_PARSE;
    if (st != PGR_OK)
    {
        pgr_warn(msg, "image %u is %s; texture %u %s", ii,
                 st == PGR_ERR_UNSUPPORTED ? "not a PNG or JPEG"
                 : "unreadable, or larger than this tool accepts", (unsigned)ti,
                 placeholder ? "gets a 1 x 1 grey placeholder, keeping its texture coordinates"
                             : "is skipped");
        free(bytes);
        if (placeholder)
        {
            st = add_placeholder_texture(ct, scene, index);
            if (st == PGR_OK)
                map[ti] = *index;
            return st;
        }
        return PGR_OK;
    }
    if (bytes == NULL)
    {
        bytes = (uint8_t *)malloc(size);
        if (bytes == NULL)
            return PGR_ERR_NOMEM;
        memcpy(bytes, view_bytes, size);
    }
    i = pgr_scene_add_texture(scene, ct->name != NULL ? ct->name : im->name, &t);
    if (i < 0)
    {
        free(bytes);
        return PGR_ERR_NOMEM;
    }
    t->bytes = bytes;
    t->size = size;
    t->mime = mime;
    if (ct->sampler != NULL)
    {
        t->wrap_s = wrap_mode(ct->sampler->wrap_s);
        t->wrap_t = wrap_mode(ct->sampler->wrap_t);
    }
    map[ti] = *index = i;
    return PGR_OK;
}

/* Bake the base colour texture's KHR_texture_transform into a primitive's
   texture coordinates, as the extension defines it: uv' = T R S uv, with
   the rotation counter-clockwise in UV space. */
static void
bake_texture_transform(const cgltf_material *cm, float *uvs, uint32_t count)
{
    const cgltf_texture_view *v = base_view(cm);
    double c, s, su, sv;
    uint32_t i;

    if (v == NULL || !v->has_transform || uvs == NULL)
        return;
    c = cos(v->transform.rotation);
    s = sin(v->transform.rotation);
    su = v->transform.scale[0];
    sv = v->transform.scale[1];
    for (i = 0; i < count; i++)
    {
        double u = uvs[2 * i] * su, w = uvs[2 * i + 1] * sv;

        uvs[2 * i] = (float)(c * u + s * w + v->transform.offset[0]);
        uvs[2 * i + 1] = (float)(-s * u + c * w + v->transform.offset[1]);
    }
}

static int
read_materials(const cgltf_data *data, const char *gltf_path, pgr_scene *scene, int placeholder,
               pgr_messages *msg)
{
    cgltf_size i;
    int *map;
    int st = PGR_OK;

    map = (int *)malloc((data->textures_count ? data->textures_count : 1) * sizeof(int));
    if (map == NULL)
        return PGR_ERR_NOMEM;
    for (i = 0; i < data->textures_count; i++)
        map[i] = -2;
    for (i = 0; i < data->materials_count && st == PGR_OK; i++)
    {
        const cgltf_material *cm = &data->materials[i];
        const cgltf_texture_view *view = base_view(cm);
        pgr_material *m;
        int k, texture = -1;

        if (view != NULL)
        {
            int texcoord = view->has_transform && view->transform.has_texcoord
                         ? view->transform.texcoord : view->texcoord;

            if (texcoord != 0)
                pgr_warn_once(msg, PGR_WARN_TEXCOORD,
                              "a texture uses TEXCOORD_%d, and only TEXCOORD_0 is read; it is skipped", texcoord);
            else
            {
                st = load_texture(data, view->texture, gltf_path, map, scene, placeholder, &texture, msg);
                if (st != PGR_OK)
                    break;
            }
        }
        if (cm->normal_texture.texture != NULL || cm->occlusion_texture.texture != NULL
            || cm->emissive_texture.texture != NULL
            || cm->pbr_metallic_roughness.metallic_roughness_texture.texture != NULL
            || cm->pbr_specular_glossiness.specular_glossiness_texture.texture != NULL)
            pgr_warn_once(msg, PGR_WARN_TEXTURES,
                          "only base colour textures are read; normal, occlusion, emissive and "
                          "metallic-roughness textures are skipped");

        if (pgr_scene_add_material(scene, cm->name, &m) < 0)
        {
            st = PGR_ERR_NOMEM;
            break;
        }
        m->texture = texture;
        m->unlit = cm->unlit ? 1 : 0;
        if (cm->has_pbr_metallic_roughness)
        {
            for (k = 0; k < 4; k++)
                m->base_color[k] = cm->pbr_metallic_roughness.base_color_factor[k];
            m->metallic = cm->pbr_metallic_roughness.metallic_factor;
            m->roughness = cm->pbr_metallic_roughness.roughness_factor;
        }
        else if (cm->has_pbr_specular_glossiness)
        {
            for (k = 0; k < 4; k++)
                m->base_color[k] = cm->pbr_specular_glossiness.diffuse_factor[k];
            m->metallic = 0.0f;
            m->roughness = 1.0f - cm->pbr_specular_glossiness.glossiness_factor;
        }
        for (k = 0; k < 3; k++)
            m->emissive[k] = cm->emissive_factor[k];
        m->alpha_mode = cm->alpha_mode == cgltf_alpha_mode_mask ? PGR_ALPHA_MASK
                      : cm->alpha_mode == cgltf_alpha_mode_blend ? PGR_ALPHA_BLEND
                      : PGR_ALPHA_OPAQUE;
        m->alpha_cutoff = cm->alpha_cutoff;
        m->double_sided = cm->double_sided ? 1 : 0;
    }
    free(map);
    return st;
}

/* Unpack accessor a, of components floats per element, into a new array
   of a->count * out_components floats. A three-component colour gains an
   alpha of 1 when out_components is 4. */
static int
unpack(const cgltf_accessor *a, cgltf_size out_components, float **out)
{
    cgltf_size comps = cgltf_num_components(a->type);
    cgltf_size n = a->count * comps;
    float *f;

    *out = NULL;
    f = (float *)malloc((n ? n : 1) * sizeof(float));
    if (f == NULL)
        return PGR_ERR_NOMEM;
    if (n > 0 && cgltf_accessor_unpack_floats(a, f, n) != n)
    {
        free(f);
        return PGR_ERR_PARSE;
    }
    if (comps == 3 && out_components == 4)
    {
        float *g = (float *)malloc((a->count ? a->count : 1) * 4 * sizeof(float));
        cgltf_size i;

        if (g == NULL)
        {
            free(f);
            return PGR_ERR_NOMEM;
        }
        for (i = 0; i < a->count; i++)
        {
            g[4 * i] = f[3 * i];
            g[4 * i + 1] = f[3 * i + 1];
            g[4 * i + 2] = f[3 * i + 2];
            g[4 * i + 3] = 1.0f;
        }
        free(f);
        f = g;
    }
    *out = f;
    return PGR_OK;
}

/* An attribute is used only when it has the type glTF requires and one
   element per vertex; otherwise it is skipped with a warning. */
static const cgltf_accessor *
usable(const cgltf_accessor *a, cgltf_size vertices, cgltf_type t1, cgltf_type t2,
       const char *what, pgr_messages *msg)
{
    if (a == NULL)
        return NULL;
    if ((a->type != t1 && a->type != t2) || a->count != vertices)
    {
        pgr_warn_once(msg, PGR_WARN_ATTRIBUTE,
                      "a primitive's %s does not match its positions; it is skipped", what);
        return NULL;
    }
    return a;
}

typedef struct
{
    uint32_t *v;
    uint32_t n, cap;
} index_list;

/* Append one index. A list cannot pass 2^32 - 1 entries: a strip or fan of
   n indices makes 3 (n - 2), which for a long one would not fit. */
static int
push(index_list *l, uint32_t a)
{
    if (l->n == l->cap)
    {
        uint32_t cap;
        uint32_t *v;

        if (l->cap == 0xffffffffu)
            return PGR_ERR_NOMEM;
        cap = l->cap == 0 ? 64 : l->cap > 0x7fffffffu ? 0xffffffffu : l->cap * 2;
        v = (uint32_t *)realloc(l->v, (size_t)cap * sizeof(uint32_t));
        if (v == NULL)
            return PGR_ERR_NOMEM;
        l->v = v;
        l->cap = cap;
    }
    l->v[l->n++] = a;
    return PGR_OK;
}

static int
push_triangle(index_list *l, uint32_t a, uint32_t b, uint32_t c, uint32_t *dropped)
{
    if (a == b || b == c || a == c)
    {
        (*dropped)++;
        return PGR_OK;
    }
    if (push(l, a) != PGR_OK || push(l, b) != PGR_OK || push(l, c) != PGR_OK)
        return PGR_ERR_NOMEM;
    return PGR_OK;
}

static int
push_segment(index_list *l, uint32_t a, uint32_t b, uint32_t *dropped)
{
    if (a == b)
    {
        (*dropped)++;
        return PGR_OK;
    }
    if (push(l, a) != PGR_OK || push(l, b) != PGR_OK)
        return PGR_ERR_NOMEM;
    return PGR_OK;
}

/* Turn the primitive's index stream src (n entries) into triangles or
   segments, in glTF's order for strips and fans. */
static int
assemble(cgltf_primitive_type type, const uint32_t *src, uint32_t n, index_list *out,
         uint32_t *dropped)
{
    uint32_t i;
    int st = PGR_OK;

    switch (type)
    {
    case cgltf_primitive_type_triangles:
        for (i = 0; i + 2 < n && st == PGR_OK; i += 3)
            st = push_triangle(out, src[i], src[i + 1], src[i + 2], dropped);
        break;
    case cgltf_primitive_type_triangle_strip:
        /* Triangle i is (v[i], v[i + 1 + i % 2], v[i + 2 - i % 2]). */
        for (i = 0; i + 2 < n && st == PGR_OK; i++)
        {
            if (i % 2 == 0)
                st = push_triangle(out, src[i], src[i + 1], src[i + 2], dropped);
            else
                st = push_triangle(out, src[i], src[i + 2], src[i + 1], dropped);
        }
        break;
    case cgltf_primitive_type_triangle_fan:
        /* Triangle i is (v[i + 1], v[i + 2], v[0]). */
        for (i = 0; i + 2 < n && st == PGR_OK; i++)
            st = push_triangle(out, src[i + 1], src[i + 2], src[0], dropped);
        break;
    case cgltf_primitive_type_lines:
        for (i = 0; i + 1 < n && st == PGR_OK; i += 2)
            st = push_segment(out, src[i], src[i + 1], dropped);
        break;
    case cgltf_primitive_type_line_strip:
    case cgltf_primitive_type_line_loop:
        for (i = 0; i + 1 < n && st == PGR_OK; i++)
            st = push_segment(out, src[i], src[i + 1], dropped);
        if (type == cgltf_primitive_type_line_loop && n >= 2 && st == PGR_OK)
            st = push_segment(out, src[n - 1], src[0], dropped);
        break;
    default:
        break;
    }
    return st;
}

/* Normalise every normal; 0 when one has no direction, so that the set is
   dropped and normals are computed later instead. */
static int
normalise(float *n, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++)
    {
        float *v = &n[3 * i];
        double len = sqrt((double)v[0] * v[0] + (double)v[1] * v[1] + (double)v[2] * v[2]);

        if (!(len > 1e-12) || !isfinite(len))
            return 0;
        v[0] = (float)(v[0] / len);
        v[1] = (float)(v[1] / len);
        v[2] = (float)(v[2] / len);
    }
    return 1;
}

int
pgr_draco_attribute_id(const cgltf_data *data, const cgltf_attribute *at)
{
    if (data == NULL || at == NULL || at->data == NULL || at->data < data->accessors
        || at->data >= data->accessors + data->accessors_count)
        return -1;
    return (int)(at->data - data->accessors);
}

/* A KHR_draco_mesh_compression primitive's positions, and NORMAL,
   TEXCOORD_0 and COLOR_0 when its Draco data has them, with its triangles
   as an index stream into them. expected is the vertex count its accessors
   state; the decoded count is what is used, in *nv. An attribute of the
   wrong size is skipped with a warning, as for an uncompressed primitive. */
static int
decode_draco(const cgltf_data *data, const cgltf_primitive *cp, uint32_t expected,
             float **positions, float **normals, float **uvs, float **colors, uint32_t **src,
             uint32_t *n_src, uint32_t *nv, pgr_messages *msg)
{
    const cgltf_draco_mesh_compression *dc = &cp->draco_mesh_compression;
    const cgltf_buffer_view *v = dc->buffer_view;
    int ids[4] = { -1, -1, -1, -1 };     /* position, normal, texcoord, colour */
    ds_mesh m;
    cgltf_size a;
    uint32_t i;
    int r;

    if (cp->type != cgltf_primitive_type_triangles)
    {
        pgr_error(msg, "a Draco-compressed primitive is not in TRIANGLES mode, which is the only "
                  "mode read with Draco");
        return PGR_ERR_UNSUPPORTED;
    }
    /* check_layout has made sure the view lies within its buffer. */
    if (v == NULL || v->buffer == NULL || v->buffer->data == NULL || v->size == 0)
    {
        pgr_error(msg, "a Draco-compressed primitive has no data");
        return PGR_ERR_PARSE;
    }
    for (a = 0; a < dc->attributes_count; a++)
    {
        const cgltf_attribute *at = &dc->attributes[a];
        int slot = at->index != 0 ? -1
                 : at->type == cgltf_attribute_type_position ? 0
                 : at->type == cgltf_attribute_type_normal ? 1
                 : at->type == cgltf_attribute_type_texcoord ? 2
                 : at->type == cgltf_attribute_type_color ? 3 : -1;

        if (slot >= 0)
            ids[slot] = pgr_draco_attribute_id(data, at);
    }
    if (ids[0] < 0)
    {
        pgr_error(msg, "a Draco-compressed primitive has no POSITION in its Draco data");
        return PGR_ERR_PARSE;
    }

    r = ds_decode((const uint8_t *)v->buffer->data + v->offset, v->size, ids, 4, &m);
    if (r != DS_OK)
    {
        pgr_error(msg, r == DS_ERR_NOMEM ? "out of memory decoding a Draco-compressed primitive"
                  : "a Draco-compressed primitive cannot be decoded");
        return r == DS_ERR_NOMEM ? PGR_ERR_NOMEM : PGR_ERR_PARSE;
    }
    if (m.num_points == 0 || m.attributes[0].data == NULL || m.attributes[0].num_components != 3
        || m.num_faces > 0xffffffffu / 3)
    {
        ds_mesh_free(&m);
        pgr_error(msg, "a Draco-compressed primitive has no usable positions");
        return PGR_ERR_PARSE;
    }
    if (m.num_points != expected)
        pgr_warn_once(msg, PGR_WARN_DRACO,
                      "a Draco-compressed primitive decodes to %u points where its accessors say %u; "
                      "the decoded points are used", m.num_points, expected);

    *nv = m.num_points;
    *positions = m.attributes[0].data;
    m.attributes[0].data = NULL;
    if (m.attributes[1].data != NULL && m.attributes[1].num_components == 3)
    {
        *normals = m.attributes[1].data;
        m.attributes[1].data = NULL;
    }
    else if (m.attributes[1].data != NULL)
        pgr_warn_once(msg, PGR_WARN_ATTRIBUTE, "a primitive's NORMAL does not match its positions; it is skipped");
    if (m.attributes[2].data != NULL && m.attributes[2].num_components == 2)
    {
        *uvs = m.attributes[2].data;
        m.attributes[2].data = NULL;
    }
    else if (m.attributes[2].data != NULL)
        pgr_warn_once(msg, PGR_WARN_ATTRIBUTE, "a primitive's TEXCOORD_0 does not match its positions; it is skipped");
    if (m.attributes[3].data != NULL && m.attributes[3].num_components == 4)
    {
        *colors = m.attributes[3].data;
        m.attributes[3].data = NULL;
    }
    else if (m.attributes[3].data != NULL && m.attributes[3].num_components == 3)
    {
        const float *c3 = m.attributes[3].data;
        float *c4 = (float *)malloc((size_t)m.num_points * 4 * sizeof(float));

        if (c4 == NULL)
        {
            ds_mesh_free(&m);
            return PGR_ERR_NOMEM;
        }
        for (i = 0; i < m.num_points; i++)
        {
            c4[4 * i] = c3[3 * i];
            c4[4 * i + 1] = c3[3 * i + 1];
            c4[4 * i + 2] = c3[3 * i + 2];
            c4[4 * i + 3] = 1.0f;
        }
        *colors = c4;
    }
    else if (m.attributes[3].data != NULL)
        pgr_warn_once(msg, PGR_WARN_ATTRIBUTE, "a primitive's COLOR_0 does not match its positions; it is skipped");

    *src = m.indices;
    *n_src = 3 * m.num_faces;
    m.indices = NULL;
    ds_mesh_free(&m);
    return PGR_OK;
}

static int
read_primitive(const cgltf_data *data, const cgltf_primitive *cp, pgr_mesh *mesh,
               pgr_messages *msg)
{
    const cgltf_accessor *pos = NULL, *nrm = NULL, *tex = NULL, *col = NULL;
    float *positions = NULL, *normals = NULL, *uvs = NULL, *colors = NULL;
    uint32_t *src = NULL;
    index_list out = { NULL, 0, 0 };
    uint32_t nv, n_src = 0, i, dropped = 0;
    int mode, st = PGR_OK, draco = 0;
    cgltf_size a;
    pgr_primitive *p;

    switch (cp->type)
    {
    case cgltf_primitive_type_points:
        pgr_warn_once(msg, PGR_WARN_POINTS, "point primitives are not supported; they are skipped");
        return PGR_OK;
    case cgltf_primitive_type_lines:
    case cgltf_primitive_type_line_loop:
    case cgltf_primitive_type_line_strip:
        mode = PGR_LINES;
        break;
    case cgltf_primitive_type_triangles:
    case cgltf_primitive_type_triangle_strip:
    case cgltf_primitive_type_triangle_fan:
        mode = PGR_TRIANGLES;
        break;
    default:
        pgr_error(msg, "a primitive has an unknown mode");
        return PGR_ERR_PARSE;
    }
    if (cp->targets_count > 0)
        pgr_warn_once(msg, PGR_WARN_MORPH_TARGETS, "morph targets are not supported; the base shape is used");

    for (a = 0; a < cp->attributes_count; a++)
    {
        const cgltf_attribute *at = &cp->attributes[a];

        if (at->type == cgltf_attribute_type_position && at->index == 0)
            pos = at->data;
        else if (at->type == cgltf_attribute_type_normal && at->index == 0)
            nrm = at->data;
        else if (at->type == cgltf_attribute_type_texcoord && at->index == 0)
            tex = at->data;
        else if (at->type == cgltf_attribute_type_color && at->index == 0)
            col = at->data;
    }
    if (pos == NULL || pos->count == 0)
    {
        pgr_warn_once(msg, PGR_WARN_NO_POSITION, "a primitive without positions is skipped");
        return PGR_OK;
    }
    if (cp->has_draco_mesh_compression)
    {
        if (ds_available())
            draco = 1;
        else if (pos->buffer_view == NULL && !pos->is_sparse)
        {
            pgr_error(msg, "a primitive is stored only with KHR_draco_mesh_compression, which this "
                      "build does not read: configure prc_glb_rw with -DPRC_GLB_WITH_DRACO=ON");
            return PGR_ERR_UNSUPPORTED;
        }
        else
            pgr_warn_once(msg, PGR_WARN_DRACO,
                          "a primitive is also stored with KHR_draco_mesh_compression, which this build "
                          "does not read; its uncompressed copy is used");
    }
    if (pos->type != cgltf_type_vec3 || pos->count > 0xffffffffu)
    {
        pgr_warn_once(msg, PGR_WARN_NO_POSITION, "a primitive without usable positions is skipped");
        return PGR_OK;
    }
    nv = (uint32_t)pos->count;

    if (draco)
    {
        /* The decoded mesh replaces the accessors' data and the index
           stream: Draco may have reordered the points. */
        st = decode_draco(data, cp, nv, &positions, &normals, &uvs, &colors, &src, &n_src, &nv, msg);
        if (st == PGR_OK && uvs != NULL)
            bake_texture_transform(cp->material, uvs, nv);
    }
    else
    {
        nrm = usable(nrm, nv, cgltf_type_vec3, cgltf_type_vec3, "NORMAL", msg);
        tex = usable(tex, nv, cgltf_type_vec2, cgltf_type_vec2, "TEXCOORD_0", msg);
        col = usable(col, nv, cgltf_type_vec3, cgltf_type_vec4, "COLOR_0", msg);

        st = unpack(pos, 3, &positions);
        if (st == PGR_OK && nrm != NULL)
            st = unpack(nrm, 3, &normals);
        if (st == PGR_OK && tex != NULL)
        {
            st = unpack(tex, 2, &uvs);
            if (st == PGR_OK)
                bake_texture_transform(cp->material, uvs, nv);
        }
        if (st == PGR_OK && col != NULL)
            st = unpack(col, 4, &colors);
    }
    if (st == PGR_OK && normals != NULL && !normalise(normals, nv))
    {
        pgr_warn_once(msg, PGR_WARN_ZERO_NORMAL,
                      "a primitive has a normal of zero length; its normals are dropped and will be computed");
        free(normals);
        normals = NULL;
    }

    /* The index stream: the primitive's own, or 0 .. nv - 1. */
    if (st == PGR_OK && !draco)
    {
        if (cp->indices != NULL)
        {
            const cgltf_accessor *ia = cp->indices;

            if (ia->type != cgltf_type_scalar || ia->is_sparse || ia->buffer_view == NULL
                || ia->count > 0xffffffffu)
            {
                pgr_error(msg, "a primitive's indices are not a plain scalar accessor");
                st = PGR_ERR_PARSE;
            }
            else
            {
                n_src = (uint32_t)ia->count;
                src = (uint32_t *)malloc((n_src ? n_src : 1) * sizeof(uint32_t));
                if (src == NULL)
                    st = PGR_ERR_NOMEM;
                else if (n_src > 0 && cgltf_accessor_unpack_indices(ia, src, sizeof(uint32_t), n_src) != n_src)
                {
                    pgr_error(msg, "a primitive's indices could not be read");
                    st = PGR_ERR_PARSE;
                }
            }
        }
        else
        {
            n_src = nv;
            src = (uint32_t *)malloc(n_src * sizeof(uint32_t));
            if (src == NULL)
                st = PGR_ERR_NOMEM;
            else
                for (i = 0; i < n_src; i++)
                    src[i] = i;
        }
    }
    for (i = 0; st == PGR_OK && i < n_src; i++)
    {
        if (src[i] >= nv)
        {
            pgr_error(msg, "a primitive's index %u is out of range (%u vertices)", src[i], nv);
            st = PGR_ERR_PARSE;
        }
    }
    if (st == PGR_OK)
        st = assemble(cp->type, src, n_src, &out, &dropped);
    if (st == PGR_OK && dropped > 0)
        pgr_warn_once(msg, PGR_WARN_DEGENERATE,
                      "triangles or segments that repeat a vertex are dropped (%u in one primitive)", dropped);

    if (st == PGR_OK && out.n == 0)
    {
        pgr_warn_once(msg, PGR_WARN_EMPTY_MESH, "a primitive with nothing to draw is skipped");
    }
    else if (st == PGR_OK)
    {
        if (pgr_mesh_add_primitive(mesh, mode, &p) < 0)
            st = PGR_ERR_NOMEM;
        else
        {
            p->num_vertices = nv;
            p->positions = positions;
            p->normals = normals;
            p->uvs = uvs;
            p->colors = colors;
            p->num_indices = out.n;
            p->indices = out.v;
            p->material = cp->material != NULL ? (int)cgltf_material_index(data, cp->material) : -1;
            positions = normals = uvs = colors = NULL;
            out.v = NULL;
        }
    }
    free(positions);
    free(normals);
    free(uvs);
    free(colors);
    free(src);
    free(out.v);
    return st;
}

static int
read_meshes(const cgltf_data *data, pgr_scene *scene, pgr_messages *msg)
{
    cgltf_size i, j;
    int st;

    for (i = 0; i < data->meshes_count; i++)
    {
        const cgltf_mesh *cm = &data->meshes[i];
        int index = pgr_scene_add_mesh(scene, cm->name, NULL);

        if (index < 0)
            return PGR_ERR_NOMEM;
        for (j = 0; j < cm->primitives_count; j++)
        {
            st = read_primitive(data, &cm->primitives[j], &scene->meshes[index], msg);
            if (st != PGR_OK)
                return st;
        }
    }
    return PGR_OK;
}

static int
read_nodes(const cgltf_data *data, pgr_scene *scene, pgr_messages *msg)
{
    cgltf_size i, c;
    int k;

    for (i = 0; i < data->nodes_count; i++)
    {
        const cgltf_node *cn = &data->nodes[i];
        pgr_node *n;
        cgltf_float local[16];

        if (pgr_scene_add_node(scene, cn->name, &n) < 0)
            return PGR_ERR_NOMEM;
        cgltf_node_transform_local(cn, local);
        for (k = 0; k < 16; k++)
            n->matrix[k] = local[k];
        n->has_matrix = !pgr_mat4_is_identity(n->matrix, 0.0);
        n->mesh = cn->mesh != NULL ? (int)cgltf_mesh_index(data, cn->mesh) : -1;
        if (cn->skin != NULL)
            pgr_warn_once(msg, PGR_WARN_SKINS, "skins are not supported; meshes are kept in their bind pose");
        if (cn->camera != NULL)
            pgr_warn_once(msg, PGR_WARN_CAMERAS, "cameras are not supported; they are skipped");
        if (cn->light != NULL)
            pgr_warn_once(msg, PGR_WARN_LIGHTS, "lights are not supported; they are skipped");
        if (cn->has_mesh_gpu_instancing)
            pgr_warn_once(msg, PGR_WARN_EXTENSION,
                          "EXT_mesh_gpu_instancing is not supported; each mesh is placed once");
    }
    for (i = 0; i < data->nodes_count; i++)
    {
        const cgltf_node *cn = &data->nodes[i];

        for (c = 0; c < cn->children_count; c++)
            if (pgr_node_add_child(scene, (uint32_t)i, (uint32_t)cgltf_node_index(data, cn->children[c])) < 0)
                return PGR_ERR_NOMEM;
    }
    return PGR_OK;
}

static int
read_roots(const cgltf_data *data, const cgltf_scene *chosen, pgr_scene *scene)
{
    cgltf_size i;

    if (chosen != NULL)
    {
        for (i = 0; i < chosen->nodes_count; i++)
            if (pgr_scene_add_root(scene, (uint32_t)cgltf_node_index(data, chosen->nodes[i])) < 0)
                return PGR_ERR_NOMEM;
        return PGR_OK;
    }
    /* No scene: every node without a parent is a root. */
    for (i = 0; i < data->nodes_count; i++)
        if (data->nodes[i].parent == NULL)
            if (pgr_scene_add_root(scene, (uint32_t)i) < 0)
                return PGR_ERR_NOMEM;
    return PGR_OK;
}

int
pgr_glb_read(const char *path, const pgr_glb_read_options *options, pgr_scene *scene)
{
    pgr_messages *msg = options != NULL ? options->messages : NULL;
    cgltf_options copt;
    cgltf_data *data = NULL;
    const cgltf_scene *chosen;
    cgltf_result r;
    char stem[256];
    int st;

    if (path == NULL || scene == NULL)
        return PGR_ERR_ARG;
    memset(&copt, 0, sizeof(copt));

    r = cgltf_parse_file(&copt, path, &data);
    if (r != cgltf_result_success)
    {
        pgr_error(msg, "%s: %s", path, result_text(r));
        return r == cgltf_result_out_of_memory ? PGR_ERR_NOMEM : PGR_ERR_PARSE;
    }
    st = check_required_extensions(data, options != NULL ? options->placeholder_textures : 0, msg);
    if (st == PGR_OK)
        st = check_layout(data, msg);
    if (st == PGR_OK)
        st = load_external_buffers(data, path, msg);
    if (st == PGR_OK)
    {
        r = cgltf_load_buffers(&copt, data, path);
        if (r == cgltf_result_success)
            r = cgltf_validate(data);
        if (r != cgltf_result_success)
        {
            pgr_error(msg, "%s: %s", path, result_text(r));
            st = r == cgltf_result_out_of_memory ? PGR_ERR_NOMEM : PGR_ERR_PARSE;
        }
    }
    if (st == PGR_OK)
        decode_names(data);
    if (st == PGR_OK && data->animations_count > 0)
        pgr_warn_once(msg, PGR_WARN_ANIMATIONS, "animations are not supported; they are skipped");

    chosen = data->scene != NULL ? data->scene : data->scenes_count > 0 ? &data->scenes[0] : NULL;
    if (st == PGR_OK && data->scenes_count > 1)
        pgr_warn_once(msg, PGR_WARN_MULTIPLE_SCENES, "the file has %u scenes; only scene %u is read",
                      (unsigned)data->scenes_count, (unsigned)(chosen - data->scenes));

    if (st == PGR_OK)
        st = read_materials(data, path, scene,
                            options != NULL ? options->placeholder_textures : 0, msg);
    if (st == PGR_OK)
        st = read_meshes(data, scene, msg);
    if (st == PGR_OK)
        st = read_nodes(data, scene, msg);
    if (st == PGR_OK)
        st = read_roots(data, chosen, scene);
    if (st == PGR_OK)
    {
        if (chosen != NULL && chosen->name != NULL && chosen->name[0] != '\0')
            scene->model_name = pgr_strdup(chosen->name);
        else
        {
            file_stem(path, stem, sizeof(stem));
            scene->model_name = pgr_strdup(stem);
        }
        if (scene->model_name == NULL)
            st = PGR_ERR_NOMEM;
    }
    if (st == PGR_OK)
    {
        scene->up_axis = PGR_Y_UP;
        scene->unit_scale_to_m = 1.0;
        if (pgr_scene_check(scene) != PGR_OK)
        {
            pgr_error(msg, "%s: the node hierarchy is not a tree", path);
            st = PGR_ERR_PARSE;
        }
    }
    cgltf_free(data);
    return st;
}
