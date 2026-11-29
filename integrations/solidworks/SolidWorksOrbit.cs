using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Linq;
using SolidWorks.Interop.sldworks;

namespace TrackpadCAD
{
    internal sealed class SolidWorksOrbit
    {
        private Point? pivot;
        internal Point? AutomaticHit { get; private set; }
        internal long PickTicks { get; private set; }

        internal void Reset() { pivot = AutomaticHit = null; PickTicks = 0; }

        private readonly Dictionary<IComponent2, double[]> boxes = new Dictionary<IComponent2, double[]>();
        private DAssemblyDocEvents_Event assemblyEvents;
        private int modelStamp;
        private bool dragging;
        private double[] assemblyBounds;

        internal void TrackAssembly(DAssemblyDocEvents_Event assembly)
        {
            var previous = assemblyEvents;
            assemblyEvents = null;
            if (previous != null)
            {
                try
                {
                    previous.ComponentMoveNotify2 -= ComponentsMoved;
                    previous.DragStateChangeNotify -= DragChanged;
                    previous.RegenPostNotify -= InvalidateBounds;
                    previous.ComponentVisibleChangeNotify -= InvalidateBounds;
                    previous.BodyVisibleChangeNotify -= InvalidateBounds;
                    previous.ActiveDisplayStateChangePreNotify -= InvalidateBounds;
                }
                catch (InvalidComObjectException) { /* The document already closed. */ }
                catch (COMException) { /* The source can disconnect during teardown. */ }
            }
            InvalidateBounds();
            dragging = false;
            assemblyEvents = assembly;
            if (assembly != null)
            {
                assembly.ComponentMoveNotify2 += ComponentsMoved;
                assembly.DragStateChangeNotify += DragChanged;
                assembly.RegenPostNotify += InvalidateBounds;
                assembly.ComponentVisibleChangeNotify += InvalidateBounds;
                assembly.BodyVisibleChangeNotify += InvalidateBounds;
                assembly.ActiveDisplayStateChangePreNotify += InvalidateBounds;
            }
        }

        private int ComponentsMoved(ref object components) { return InvalidateBounds(); }
        private int DragChanged(bool started) { dragging = started; return InvalidateBounds(); }
        private int InvalidateBounds()
        {
            boxes.Clear();
            assemblyBounds = null;
            return 0;
        }

        internal void Apply(IModelDoc2 document, IModelView view, IMathUtility math, NavigationSettings settings,
                            double yaw, double pitch)
        {
            if (settings.Style == OrbitStyle.Free && settings.Center == OrbitCenter.View)
            {
                view.RotateAboutCenter(pitch, yaw);
                return;
            }

            var orientation = (double[])view.Orientation3.ArrayData;
            var right = new Point(orientation[0], orientation[3], orientation[6]);
            var up = new Point(orientation[1], orientation[4], orientation[7]);
            var back = new Point(orientation[2], orientation[5], orientation[8]);
            var translation = new Point((double[])view.Translation3.ArrayData);
            double scale = view.Scale2;
            if (!(scale > 0) || double.IsInfinity(scale))
                return;

            if (!pivot.HasValue)
            {
                Point? center = null;
                if (settings.Center == OrbitCenter.Automatic)
                {
                    long started = Stopwatch.GetTimestamp();
                    try { center = AutomaticHit = PickSurface(document, view, back); }
                    catch (COMException) { /* Geometry can be unavailable during a preview. */ }
                    PickTicks = Stopwatch.GetTimestamp() - started;
                }
                else if (settings.Center != OrbitCenter.View)
                    center = ResolveModelPivot(document, settings.Center);
                // In view coordinates the screen center is X=Y=0. Use the view plane for its depth.
                pivot = center ?? (right * translation.X + up * translation.Y + back * translation.Z) * (-1 / scale);
            }
            var centerWorld = pivot.Value;
            var previous = new Point(right.Dot(centerWorld), up.Dot(centerWorld), back.Dot(centerWorld));
            var anchor = AutomaticHit.HasValue ?
                centerWorld.Transform((double[])view.Transform.ArrayData) : (Point?)null;

            if (settings.Style == OrbitStyle.Free)
            {
                // Same screen axes as RotateAboutCenter, with an explicit model-space pivot.
                yaw = -yaw;
                pitch = -pitch;
                back = back.Rotate(right, pitch).Rotate(up, yaw);
                right = right.Rotate(up, yaw);
            }
            else
            {
                var modelUp = settings.Style == OrbitStyle.ConstrainedZ ? new Point(0, 0, 1) : new Point(0, 1, 0);
                Constrain(ref right, ref back, modelUp, yaw, pitch);
            }
            up = back.Cross(right);

            var rotated = new Point(right.Dot(centerWorld), up.Dot(centerWorld), back.Dot(centerWorld));
            var compensated = translation + (previous - rotated) * scale;
            var rotation = (MathTransform)math.CreateTransform(new double[]
            {
                right.X, up.X, back.X, right.Y, up.Y, back.Y, right.Z, up.Z, back.Z,
                0, 0, 0, 1, 0, 0, 0
            });
            var offset = (MathVector)math.CreateVector(new[] { compensated.X, compensated.Y, compensated.Z });
            view.Orientation3 = rotation;
            view.Translation3 = offset;
            if (anchor.HasValue)
            {
                // SOLIDWORKS can rebase the pixel transform on the first orientation write.
                var modelToScreen = (double[])view.Transform.ArrayData;
                double pixelsPerMeter = modelToScreen[12];
                if (pixelsPerMeter > 0)
                {
                    Point error = anchor.Value - centerWorld.Transform(modelToScreen);
                    if (error.Dot(error) > 1e-8)
                    {
                        var actual = new Point((double[])view.Translation3.ArrayData);
                        var corrected = actual + new Point(error.X, -error.Y, -error.Z) * (view.Scale2 / pixelsPerMeter);
                        view.Translation3 = (MathVector)math.CreateVector(new[] { corrected.X, corrected.Y, corrected.Z });
                    }
                }
            }
        }

        private Point? PickSurface(IModelDoc2 document, IModelView view, Point back)
        {
            long deadline = Stopwatch.GetTimestamp() + Stopwatch.Frequency * 35 / 1000;
            double[] bounds;
            if (document is IAssemblyDoc)
            {
                int stamp = document.GetUpdateStamp();
                if (stamp != modelStamp || assemblyEvents == null || dragging)
                    InvalidateBounds();
                modelStamp = stamp;
                bounds = assemblyBounds ?? (assemblyBounds = ModelBounds(document));
            }
            else
                bounds = ModelBounds(document);
            var window = view.GetVisibleBox() as int[];
            if (!FinitePoint(bounds, 0) || !FinitePoint(bounds, 3) || window == null || window.Length != 4 ||
                window[2] <= window[0] || window[3] <= window[1])
                return null;
            var handle = new IntPtr(view.GetViewHWndx64());
            var topLeft = new Native.ClientPoint { X = window[0], Y = window[1] };
            var bottomRight = new Native.ClientPoint { X = window[2], Y = window[3] };
            if (!Native.ScreenToClient(handle, ref topLeft) || !Native.ScreenToClient(handle, ref bottomRight))
                return null;

            var screenToModel = (double[])view.Transform.IInverse().ArrayData;
            var midpoint = (new Point(bounds) + new Point(bounds, 3)) * .5;
            double radius = (new Point(bounds, 3) - midpoint).Length;
            if (!(radius > 0))
                return null;
            double startDepth = midpoint.Dot(back) + 2 * radius;
            double cx = (topLeft.X + bottomRight.X) * .5, cy = (topLeft.Y + bottomRight.Y) * .5;
            double dx = (bottomRight.X - topLeft.X) * .08, dy = (bottomRight.Y - topLeft.Y) * .08;
            var screenPoints = new[] { new Point(cx, cy, 0), new Point(cx - dx, cy, 0),
                new Point(cx + dx, cy, 0), new Point(cx, cy - dy, 0), new Point(cx, cy + dy, 0) };
            Point? eye = null;
            double[] eyeScreen = view.HasPerspective() ? view.GetEyePoint() as double[] : null;
            if (FinitePoint(eyeScreen, 0))
            {
                eye = new Point(eyeScreen[0], eyeScreen[1], -eyeScreen[2]).Transform(screenToModel);
                double isoDistance = view.GetIsoPlaneDistance();
                for (int i = 0; i < screenPoints.Length; ++i)
                    screenPoints[i] = new Point(screenPoints[i].X, screenPoints[i].Y, isoDistance - eyeScreen[2]);
            }
            var rays = new Ray[screenPoints.Length];
            for (int i = 0; i < rays.Length; ++i)
            {
                var point = screenPoints[i].Transform(screenToModel);
                rays[i] = eye.HasValue ? new Ray(eye.Value, (point - eye.Value).Unit()) :
                    new Ray(point + back * (startDepth - point.Dot(back)), back * -1);
            }

            var part = document as IPartDoc;
            var bodies = part == null ? null : part.GetBodies2(-1, true) as object[];
            object[] children = null;
            if (document is IAssemblyDoc)
            {
                var root = document.ConfigurationManager.ActiveConfiguration.GetRootComponent3(false);
                if (root != null)
                    children = root.GetChildren() as object[];
            }
            for (int pass = 0; pass < 2 && Stopwatch.GetTimestamp() < deadline; ++pass)
            {
                var search = pass == 0 ? new[] { rays[0] } : rays.Skip(1).ToArray();
                var hits = new Point?[search.Length];
                var depths = Enumerable.Repeat(double.PositiveInfinity, search.Length).ToArray();
                if (part != null)
                    FindHits(document, search, hits, depths, bodies, null, deadline);
                else
                    FindAssemblyHits(document, search, hits, depths, children, deadline);
                foreach (var hit in hits)
                    if (hit.HasValue)
                        return hit;
            }
            return null;
        }

        private void FindAssemblyHits(IModelDoc2 document, Ray[] rays, Point?[] hits,
                                             double[] depths, object[] children, long deadline)
        {
            if (children == null)
                return;
            var candidates = new List<Tuple<double, IComponent2, double[]>>();
            foreach (IComponent2 component in children)
            {
                if (Stopwatch.GetTimestamp() >= deadline)
                    break;
                if (component.IsHidden(false) || component.IsSuppressed())
                    continue;
                double[] box;
                if (!boxes.TryGetValue(component, out box))
                {
                    box = component.GetBox(false, false) as double[];
                    if (box != null)
                        boxes[component] = box;
                }
                double priority = double.PositiveInfinity;
                for (int i = 0; i < rays.Length; ++i)
                {
                    double entry = rays[i].BoxEntry(box);
                    if (entry < depths[i])
                        priority = Math.Min(priority, entry);
                }
                if (!double.IsPositiveInfinity(priority))
                    candidates.Add(Tuple.Create(priority, component, box));
            }
            foreach (var candidate in candidates.OrderBy(item => item.Item1))
            {
                if (Stopwatch.GetTimestamp() >= deadline)
                    break;
                if (hits[0].HasValue && rays[0].BoxEntry(candidate.Item3) >= depths[0])
                    continue;
                var component = candidate.Item2;
                try
                {
                    var nested = component.GetChildren() as object[];
                    if (nested != null && nested.Length > 0)
                    {
                        FindAssemblyHits(document, rays, hits, depths, nested, deadline);
                        continue;
                    }
                    object bodyInfo;
                    var bodies = component.GetBodies3(-1, out bodyInfo) as object[];
                    var transform = component.GetTotalTransform(true);
                    if (bodies != null && transform != null)
                        FindHits(document, rays, hits, depths,
                            bodies.Where(body => ((IBody2)body).Visible).ToArray(), transform, deadline);
                }
                catch (COMException) { /* A component may be unavailable during resolve or rebuild. */ }
            }
        }

        private static void FindHits(IModelDoc2 document, Ray[] rays, Point?[] hits, double[] depths,
                                     object[] bodies, MathTransform modelFromComponent, long deadline)
        {
            if (bodies == null || bodies.Length == 0)
                return;
            var inverse = modelFromComponent == null ? null : (double[])modelFromComponent.IInverse().ArrayData;
            var forward = modelFromComponent == null ? null : (double[])modelFromComponent.ArrayData;
            var starts = new double[rays.Length * 3];
            var directions = new double[starts.Length];
            for (int i = 0; i < rays.Length; ++i)
            {
                Point origin = rays[i].Origin, end = origin + rays[i].Direction;
                if (inverse != null)
                {
                    origin = origin.Transform(inverse);
                    end = end.Transform(inverse);
                }
                origin.CopyTo(starts, i * 3);
                (end - origin).Unit().CopyTo(directions, i * 3);
            }
            // Options 0 returns six doubles per hit: body index, ray index, type, and XYZ.
            var dispatchBodies = bodies.Select(body => new DispatchWrapper(body)).ToArray();
            if (Stopwatch.GetTimestamp() >= deadline)
                return;
            if (document.Extension.RayIntersections(dispatchBodies, starts, directions, 0, 1e-7, 0, false) <= 0)
                return;
            var intersections = document.GetRayIntersectionsPoints() as double[];
            if (intersections == null)
                return;
            for (int i = 0; i + 5 < intersections.Length; i += 6)
            {
                int ray = (int)intersections[i + 1];
                if (ray < 0 || ray >= rays.Length || !FinitePoint(intersections, i + 3))
                    continue;
                var point = new Point(intersections, i + 3);
                if (forward != null)
                    point = point.Transform(forward);
                double depth = (point - rays[ray].Origin).Dot(rays[ray].Direction);
                if (depth >= 0 && depth < depths[ray])
                {
                    hits[ray] = point;
                    depths[ray] = depth;
                }
            }
        }

        private struct Ray
        {
            internal readonly Point Origin, Direction;
            internal Ray(Point origin, Point direction) { Origin = origin; Direction = direction; }
            internal double BoxEntry(double[] bounds)
            {
                // An unavailable component box leaves exact body intersection as the fallback.
                if (!FinitePoint(bounds, 0) || !FinitePoint(bounds, 3))
                    return 0;
                double near = 0, far = double.PositiveInfinity;
                if (!Clip(Origin.X, Direction.X, bounds[0], bounds[3], ref near, ref far) ||
                    !Clip(Origin.Y, Direction.Y, bounds[1], bounds[4], ref near, ref far) ||
                    !Clip(Origin.Z, Direction.Z, bounds[2], bounds[5], ref near, ref far))
                    return double.PositiveInfinity;
                return near;
            }
            private static bool Clip(double origin, double direction, double min, double max, ref double near, ref double far)
            {
                if (Math.Abs(direction) < 1e-12)
                    return origin >= min && origin <= max;
                double a = (min - origin) / direction, b = (max - origin) / direction;
                near = Math.Max(near, Math.Min(a, b));
                far = Math.Min(far, Math.Max(a, b));
                return near <= far;
            }
        }

        private static double[] ModelBounds(IModelDoc2 document)
        {
            var part = document as IPartDoc;
            var assembly = document as IAssemblyDoc;
            // Part box stays in meters. Assembly option 0 excludes planes and sketches.
            return (part != null ? part.GetPartBox(true) : assembly == null ? null : assembly.GetBox(0)) as double[];
        }

        internal static void Constrain(ref Point right, ref Point back, Point modelUp, double yaw, double pitch)
        {
            // As in the Fusion backend, retain the current heading at a top or bottom view.
            double vertical = back.Dot(modelUp);
            var horizontal = back - modelUp * vertical;
            double length = Math.Sqrt(horizontal.Dot(horizontal));
            var heading = length > 1e-10 ? horizontal * (1 / length) : right.Cross(modelUp).Unit();
            heading = heading.Rotate(modelUp, -yaw);
            double limit = 89.9 * Math.PI / 180;
            double elevation = Math.Max(-limit, Math.Min(limit, Math.Atan2(vertical, length) + pitch));
            back = heading * Math.Cos(elevation) + modelUp * Math.Sin(elevation);
            right = modelUp.Cross(heading).Unit();
        }

        private static Point? ResolveModelPivot(IModelDoc2 document, OrbitCenter center)
        {
            try
            {
                if (center == OrbitCenter.Selection)
                {
                    var selection = document.ISelectionManager;
                    for (int i = selection.GetSelectedObjectCount2(-1); i >= 1; --i)
                    {
                        int type = selection.GetSelectedObjectType3(i, -1);
                        if (type < 1 || type > 3) // Edge, face, or vertex.
                            continue;
                        var position = selection.GetSelectionPoint2(i, -1) as double[];
                        if (FinitePoint(position, 0))
                            return new Point(position);
                    }
                }

                var box = ModelBounds(document);
                if (FinitePoint(box, 0) && FinitePoint(box, 3))
                    return (new Point(box) + new Point(box[3], box[4], box[5])) * 0.5;
            }
            catch (System.Runtime.InteropServices.COMException)
            {
                // Geometry can be temporarily unavailable during a rebuild or preview.
            }
            return null;
        }

        private static bool FinitePoint(double[] data, int start)
        {
            if (data == null || data.Length < start + 3)
                return false;
            for (int i = start; i < start + 3; ++i)
                if (double.IsNaN(data[i]) || double.IsInfinity(data[i]))
                    return false;
            return true;
        }

        internal struct Point
        {
            internal readonly double X, Y, Z;
            internal Point(double x, double y, double z) { X = x; Y = y; Z = z; }
            internal Point(double[] values) : this(values[0], values[1], values[2]) { }
            internal Point(double[] values, int offset) : this(values[offset], values[offset + 1], values[offset + 2]) { }
            public static Point operator +(Point a, Point b) { return new Point(a.X + b.X, a.Y + b.Y, a.Z + b.Z); }
            public static Point operator -(Point a, Point b) { return new Point(a.X - b.X, a.Y - b.Y, a.Z - b.Z); }
            public static Point operator *(Point a, double factor) { return new Point(a.X * factor, a.Y * factor, a.Z * factor); }
            internal double Dot(Point a) { return X * a.X + Y * a.Y + Z * a.Z; }
            internal Point Cross(Point a) { return new Point(Y * a.Z - Z * a.Y, Z * a.X - X * a.Z, X * a.Y - Y * a.X); }
            internal double Length { get { return Math.Sqrt(Dot(this)); } }
            internal Point Unit() { return this * (1 / Length); }
            internal void CopyTo(double[] values, int offset) { values[offset] = X; values[offset + 1] = Y; values[offset + 2] = Z; }
            internal Point Transform(double[] matrix)
            {
                return new Point(
                    (X * matrix[0] + Y * matrix[3] + Z * matrix[6]) * matrix[12] + matrix[9],
                    (X * matrix[1] + Y * matrix[4] + Z * matrix[7]) * matrix[12] + matrix[10],
                    (X * matrix[2] + Y * matrix[5] + Z * matrix[8]) * matrix[12] + matrix[11]);
            }
            internal Point Rotate(Point axis, double angle)
            {
                double cosine = Math.Cos(angle);
                return this * cosine + axis.Cross(this) * Math.Sin(angle) + axis * (axis.Dot(this) * (1 - cosine));
            }
        }
    }
}
